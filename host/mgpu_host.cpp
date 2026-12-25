// SPDX-License-Identifier: MIT
// mgpu_host - the output program of MGPU Link (stage 2).
//
// A program of its own on the NEURAL card. The MGPU Link add-on, inside the game on the render card, copies every
// finished frame (and the vectors and depth it belongs to) into textures shared with this process and starts it:
//
//     mgpu_host.exe --link <game pid> <arm number>
//
// This program owns a D3D12 device and a swap chain on the neural card, shows each frame it is handed, and - so
// that add-ons loaded here see what they expect of a game - hands NVIDIA's DLSS Super Resolution a small evaluation
// per frame whose depth and motion vectors are the game's. With ReShade (dxgi.dll) and MFG Unlock beside it, MFG
// Unlock's "Add frame generation" takes this program for a game with DLSS SR and no frame generation, starts
// Streamline itself and generates frames here, on the neural card, unmodified.
//
// The DLSS SR evaluation is a stand-in: its own colour input and output are small dummies that nothing shows.
// What matters is that the call names the real depth and the real vectors (MFG Unlock tags them for DLSS-G at that
// moment) and comes once per frame, before the frame is copied to the back buffer.
//
// The window never takes the focus (the game keeps the keyboard, the mouse and the pad) and stays above the
// game's window. DLSS-G turns itself off for a window that is not the focused one, so the modules loaded in THIS
// process are answered "this window" when they ask which window is in front (stage 1 measured both).
//
// The NGX part is derived from tests/ngx_sr_app.cpp of MFG Unlock (github.com/mavismmg/MFGAdaUnlock-RenoDx, MIT).
//
// Options after --link: --no-fake-focus, --no-click-through, --standin native|full|none, --seconds N (ends by itself, for tests).
// Ctrl+Alt+Q ends it from anywhere. Log: mgpu_host.log beside the program.
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <share.h>
#include <string>
#include <vector>

#include "host_link_proto.h"
#include "tm_forge.h"   // see AFTER TONE MAP
#include <imgui.h>       // declarations only: ReShade hands over its own ImGui as a table of functions (as the add-on's panel uses it)
#include <reshade.hpp>   // this program registers itself with the ReShade it loads: the panel is opened and closed through it

// What ReShade's add-on list shows for this program.
extern "C" __declspec(dllexport) const char *NAME = "MGPU Link output";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Shows the game's frames on the neural card. Home opens this panel: MGPU Link's settings and the add-ons of the output side.";

namespace {

template <class T> struct Ptr
{
    T *p = nullptr;
    Ptr() = default;
    Ptr(const Ptr &) = delete;
    Ptr &operator=(const Ptr &) = delete;
    ~Ptr() { if (p) p->Release(); }
    T *get() const { return p; }
    T *operator->() const { return p; }
    T **put() { if (p) { p->Release(); p = nullptr; } return &p; }
    explicit operator bool() const { return p != nullptr; }
};

using InitProjectFn = NVSDK_NGX_Result(NVSDK_CONV *)(const char *, NVSDK_NGX_EngineType, const char *, const wchar_t *,
                                                     ID3D12Device *, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo *);
using ParamsFn = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Parameter **);
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV *)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *,
                                                NVSDK_NGX_Handle **);
using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV *)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                                  const NVSDK_NGX_Parameter *, PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Handle *);

FILE *g_log = nullptr;
HWND g_window = nullptr;
bool g_quit = false;
mgpu_link_header *g_hdr = nullptr;
unsigned g_ngx_lines = 0;
// The output side's own ReShade panel (MFG Unlock, RenoDX ...). While it is open this window takes the mouse (it
// stops being see-through for it); it never takes the focus. All of it lives on the main thread.
bool g_panel = false;                          // the panel is open and this window takes the mouse
int g_hotkey = 0;                              // the registered hotkey came (WM_HOTKEY): 1 Home
bool g_test_front = false;                     // HostTestWindow (a test): this window may be clicked to the front now
int g_front = 0;                               // who is in front, as the loop last saw it: 1 the game (see 'front' there)
BYTE g_key_state[256] = {};                    // the keyboard as the raw input has it while the panel is open (see PanelKey)
bool g_key_fed[256] = {};                      // keys handed to the panel as down, not yet as up
unsigned g_keys_fed = 0;                       // presses handed to the panel since the start
bool g_overlay_self = false;                   // set around this program's own open_overlay call
int g_overlay_said = -1;                       // what ReShade itself last announced for its overlay: 1 open, 0 closed
reshade::api::effect_runtime *g_runtime = nullptr;   // ReShade's runtime on this program's swap chain
unsigned g_runtimes = 0;
constexpr int kHotkeyId = 0x4D4C;

void OnInitRuntime(reshade::api::effect_runtime *runtime)
{
    ++g_runtimes;
    if (g_runtime == nullptr) g_runtime = runtime;
}
void OnDestroyRuntime(reshade::api::effect_runtime *runtime)
{
    if (g_runtime == runtime) g_runtime = nullptr;
}
bool OnOpenOverlay(reshade::api::effect_runtime *, bool open, reshade::api::input_source)
{
    if (!g_overlay_self) g_overlay_said = open ? 1 : 0;
    return false;
}

// The 5 s report is some ten lines, written on the thread that presents: each one went to the disk by itself. While
// the report is written they are held and go in one write at its end (2026-12-09). Every other line goes at once, as
// before - a line before a fault must not be lost.
bool g_log_hold = false;
void Log(const char *fmt, ...)
{
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    if (g_log)
    {
        fprintf(g_log, "%02u:%02u:%02u.%03u %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
        if (!g_log_hold) fflush(g_log);
    }
}

// NGX's own lines. Only its warnings and errors, and never more than 200 of them: the core is verbose.
void NVSDK_CONV NgxLog(const char *message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
{
    if (message == nullptr || g_ngx_lines >= 200u) return;
    if (strstr(message, "rror") == nullptr && strstr(message, "arning") == nullptr && strstr(message, "ail") == nullptr) return;
    if (strstr(message, "from cache") != nullptr) return;   // "failed to load from cache": every feature says it, it is not a failure
    char line[900];
    snprintf(line, sizeof line, "%s", message);
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (n > 0) { ++g_ngx_lines; Log("  ngx: %s", line); }
}

[[noreturn]] void Fail(const char *what, long code = 0)
{
    Log("FAIL: %s (0x%08lX)", what, static_cast<unsigned long>(code));
    if (g_hdr) g_hdr->host_state = 9u;   // the add-on turns the link off and presents the frames itself again
    if (g_log) fclose(g_log);
    ExitProcess(1);
}

void Check(HRESULT hr, const char *what)
{
    if (FAILED(hr)) Fail(what, hr);
}

std::wstring SelfFolder()
{
    wchar_t exe[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L".\\";
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (slash == nullptr) return L".\\";
    slash[1] = 0;
    return exe;
}

// Where a game's NGX static library finds the driver's NGX core.
// THE NGX CORE ALREADY HERE FIRST (2026-12-13, from a user's report and fix): with the core taken from the registry's
// path while MFG Unlock's Streamline had already loaded _nvngx.dll from another (a driver folder left from an earlier
// install, say), this process held two copies of it: the stand-in's DLSS SR went into the one MFG Unlock does not
// watch, so its frame generation never saw the call (NR and frame generation not together, "Streamline not detected").
// So the copy already loaded in this process is used when there is one; the registry's path only when there is none.
// Which one, and whether two are loaded after all, is in the log (NgxCopies).
std::wstring ModulePath(HMODULE m)
{
    wchar_t p[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(m, p, MAX_PATH);
    return (n == 0 || n >= MAX_PATH) ? std::wstring(L"?") : std::wstring(p);
}
// The copies of _nvngx.dll in this process, their paths one after another in `paths` (separated by " | ").
unsigned NgxCopies(std::wstring *paths)
{
    HMODULE mods[1024];
    DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return 0u;
    const unsigned count = need / sizeof(HMODULE) < 1024u ? static_cast<unsigned>(need / sizeof(HMODULE)) : 1024u;
    unsigned n = 0u;
    for (unsigned i = 0; i < count; ++i)
    {
        const std::wstring p = ModulePath(mods[i]);
        const size_t slash = p.find_last_of(L"\\/");
        const std::wstring name = slash == std::wstring::npos ? p : p.substr(slash + 1);
        if (_wcsicmp(name.c_str(), L"_nvngx.dll") != 0) continue;
        if (paths != nullptr) { if (n != 0u) *paths += L" | "; *paths += p; }
        ++n;
    }
    return n;
}
HMODULE LoadNgxCore()
{
    if (HMODULE here = GetModuleHandleW(L"_nvngx.dll"))
    {   // see THE NGX CORE ALREADY HERE FIRST: held once more by this program, so it stays while this program uses it
        const std::wstring p = ModulePath(here);
        HMODULE held = LoadLibraryW(p.c_str());
        return held != nullptr ? held : here;
    }
    wchar_t dir[MAX_PATH] = {};
    DWORD size = sizeof dir;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath", RRF_RT_REG_SZ,
                     nullptr, dir, &size) == ERROR_SUCCESS)
    {
        std::wstring p = dir;
        p += L"\\_nvngx.dll";
        if (HMODULE m = LoadLibraryW(p.c_str())) return m;
    }
    return LoadLibraryW(L"_nvngx.dll");
}

// Every loaded module that imports one of these three from user32 gets this window as the answer.
// Only this process is touched. Stage 1: without it DLSS-G says "window not focused" and generates nothing.
HWND WINAPI FakeWindow() { return g_window; }
unsigned PatchFocusImports()
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 == nullptr) return 0;
    const void *real[3] = { reinterpret_cast<const void *>(GetProcAddress(user32, "GetForegroundWindow")),
                            reinterpret_cast<const void *>(GetProcAddress(user32, "GetActiveWindow")),
                            reinterpret_cast<const void *>(GetProcAddress(user32, "GetFocus")) };
    HMODULE mods[1024];
    DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return 0;
    const unsigned count = need / sizeof(HMODULE) < 1024u ? static_cast<unsigned>(need / sizeof(HMODULE)) : 1024u;
    unsigned patched = 0;
    const HMODULE self = GetModuleHandleW(nullptr);
    for (unsigned i = 0; i < count; ++i)
    {
        if (mods[i] == user32 || mods[i] == self) continue;
        const BYTE *base = reinterpret_cast<const BYTE *>(mods[i]);
        const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) continue;
        const IMAGE_NT_HEADERS *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) continue;
        const IMAGE_DATA_DIRECTORY &iat = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT];
        if (iat.VirtualAddress == 0 || iat.Size < sizeof(void *)) continue;
        void **slot = reinterpret_cast<void **>(const_cast<BYTE *>(base) + iat.VirtualAddress);
        const size_t slots = iat.Size / sizeof(void *);
        for (size_t k = 0; k < slots; ++k)
        {
            if (slot[k] != real[0] && slot[k] != real[1] && slot[k] != real[2]) continue;
            DWORD old = 0;
            if (!VirtualProtect(&slot[k], sizeof(void *), PAGE_READWRITE, &old)) continue;
            slot[k] = reinterpret_cast<void *>(&FakeWindow);
            VirtualProtect(&slot[k], sizeof(void *), old, &old);
            ++patched;
        }
    }
    return patched;
}

// THE PANEL'S KEYS (2026-12-02). The panel never has the focus, so no key message comes to this window by itself.
// While the panel is open this window is registered for the keyboard's raw input as a sink (delivered whoever has
// the focus); each key is posted to this window as the WM_KEYDOWN / WM_KEYUP it would have been, which is where
// ReShade reads keys for its panel. The characters come from TranslateMessage (ReShade's own call when it keeps the
// message, the loop's otherwise) with this thread's keyboard state set to the modifiers as the raw input has them.
// Only with the game in front: what is typed into another program is not looked at. Not handed on: Home (this
// panel's key), Alt and anything pressed with it, the Windows keys.
// THE KEY RECORD (2026-12-03). "The character keeps walking as if the key were still down" came back, and the log could
// not say when: every time the panel opened, no key was down. So the last presses and releases of the keys a game
// moves with (W A S D, the arrows, Shift, Ctrl, Alt, Tab, Space, Esc, Home - never anything typed) are kept in
// memory together with what else changed (who is in front, the panel, whether the add-on holds the game's input),
// and written to the log when PrintScreen is pressed. The user presses it when the fault shows; the lines before it
// say what the keyboard did and what state each press and release fell into. A press is noted only with the game in
// front. The raw input is asked for once, at the start, and kept (it is also what feeds the panel its keys).
volatile LONG g_hl_dump_req = 0;   // PrintScreen: the frame and the HUD-less frame of the next frame that has both, to files (see THE HUD-LESS FRAME)
struct KeyNote { unsigned ms; unsigned char what, vk, value, front, panel, hold; };   // what: 0 up, 1 down, 2 in front, 3 panel, 4 input held
KeyNote g_notes[128] = {};
unsigned g_note_n = 0;
bool g_key_noted[256] = {};   // its press is in the record: its release goes there too, whoever is in front by then
int g_hold_now = 0;           // the add-on's hold_state as the loop last read it
unsigned NowMs() { SYSTEMTIME t; GetLocalTime(&t); return ((t.wHour * 60u + t.wMinute) * 60u + t.wSecond) * 1000u + t.wMilliseconds; }
void Note(unsigned char what, unsigned char vk, unsigned char value)
{
    KeyNote &n = g_notes[g_note_n++ % 128u];
    n.ms = NowMs(); n.what = what; n.vk = vk; n.value = value;
    n.front = static_cast<unsigned char>(g_front); n.panel = g_panel ? 1 : 0; n.hold = static_cast<unsigned char>(g_hold_now);
}
bool Watched(UINT vk)
{
    switch (vk)
    {
    case 'W': case 'A': case 'S': case 'D': case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
    case VK_SHIFT: case VK_CONTROL: case VK_MENU: case VK_TAB: case VK_SPACE: case VK_ESCAPE: case VK_HOME: return true;
    default: return false;
    }
}
const char *KeyName(UINT vk, char *buf, size_t size)
{
    switch (vk)
    {
    case VK_LEFT: return "Left"; case VK_RIGHT: return "Right"; case VK_UP: return "Up"; case VK_DOWN: return "Down";
    case VK_SHIFT: return "Shift"; case VK_CONTROL: return "Ctrl"; case VK_MENU: return "Alt"; case VK_TAB: return "Tab";
    case VK_SPACE: return "Space"; case VK_ESCAPE: return "Esc"; case VK_HOME: return "Home";
    default: snprintf(buf, size, "%c", static_cast<char>(vk)); return buf;
    }
}
void DumpNotes()
{
    const unsigned count = g_note_n < 128u ? g_note_n : 128u;
    char down[128] = ""; size_t at = 0;
    for (UINT vk = 1u; vk < 255u && at + 8 < sizeof down; ++vk)
        if (Watched(vk) && (g_key_state[vk] & 0x80) != 0) { char b[8]; at += static_cast<size_t>(snprintf(down + at, sizeof down - at, " %s", KeyName(vk, b, sizeof b))); }
    Log("key record: PrintScreen pressed. Of the watched keys, down on the keyboard right now:%s. The last %u entries, oldest first:", down[0] ? down : " none", count);
    for (unsigned i = 0; i < count; ++i)
    {
        const KeyNote &n = g_notes[(g_note_n - count + i) % 128u];
        const unsigned h = n.ms / 3600000u, m = n.ms / 60000u % 60u, sec = n.ms / 1000u % 60u, ms = n.ms % 1000u;
        char b[8];
        const char *state_front = n.front == 1 ? "game in front" : n.front == 2 ? "THIS PROGRAM in front" : n.front == 3 ? "ANOTHER PROGRAM in front" : "nothing in front";
        if (n.what <= 1u)
            Log("key record:   %02u:%02u:%02u.%03u  %-5s %s   | %s, panel %s, game's input %s", h, m, sec, ms, KeyName(n.vk, b, sizeof b), n.what ? "DOWN" : "up  ",
                state_front, n.panel ? "OPEN" : "closed", n.hold == 2 ? "HELD" : n.hold == 1 ? "about to be held" : "free");
        else if (n.what == 2u)
            Log("key record:   %02u:%02u:%02u.%03u  in front now: %s", h, m, sec, ms, n.value == 1 ? "the game" : n.value == 2 ? "this program" : n.value == 3 ? "another program" : "nothing");
        else if (n.what == 3u)
            Log("key record:   %02u:%02u:%02u.%03u  panel %s", h, m, sec, ms, n.value ? "OPENED" : "CLOSED");
        else
            Log("key record:   %02u:%02u:%02u.%03u  game's input: %s", h, m, sec, ms, n.value == 2 ? "HELD (kept from the game)" : n.value == 1 ? "about to be held (waiting for a key to be released)" : "free again");
    }
}

void PanelKey(HRAWINPUT handle)
{
    RAWINPUT in = {};
    UINT bytes = sizeof in;
    if (GetRawInputData(handle, RID_INPUT, &in, &bytes, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) return;
    if (in.header.dwType != RIM_TYPEKEYBOARD) return;
    const RAWKEYBOARD &k = in.data.keyboard;
    const UINT vk = k.VKey;
    if (vk == 0u || vk >= 255u) return;
    const bool up = (k.Flags & RI_KEY_BREAK) != 0;
    const bool was = (g_key_state[vk] & 0x80) != 0;
    BYTE now = up ? 0 : 0x80;
    if (vk == VK_CAPITAL || vk == VK_NUMLOCK) now |= (g_key_state[vk] & 1) ^ ((!up && !was) ? 1 : 0);   // the toggle flips on a press
    g_key_state[vk] = now;
    if (vk == VK_SNAPSHOT && !up && !was) { DumpNotes(); g_hl_dump_req = 1; }   // see THE HUD-LESS FRAME: the two pictures, once
    if (Watched(vk))
    {
        if (!up && !was && g_front == 1) { g_key_noted[vk] = true; Note(1, static_cast<unsigned char>(vk), 0); }
        else if (up && g_key_noted[vk]) { g_key_noted[vk] = false; Note(0, static_cast<unsigned char>(vk), 0); }
    }
    const bool alt = (g_key_state[VK_MENU] & 0x80) != 0, win = ((g_key_state[VK_LWIN] | g_key_state[VK_RWIN]) & 0x80) != 0;
    if (up)
    {
        if (!g_key_fed[vk]) return;   // its press was not handed on
        g_key_fed[vk] = false;
    }
    else
    {
        if (!g_panel || g_front != 1 || alt || win || vk == VK_HOME || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN || vk == VK_SNAPSHOT) return;
        g_key_fed[vk] = true;
        ++g_keys_fed;
    }
    (void)SetKeyboardState(g_key_state);
    const LPARAM lp = static_cast<LPARAM>(1u | (static_cast<unsigned>(k.MakeCode & 0xFFu) << 16) | ((k.Flags & RI_KEY_E0) ? (1u << 24) : 0u) |
                                          (up ? 0xC0000000u : (was ? 0x40000000u : 0u)));
    (void)PostMessageW(g_window, up ? WM_KEYUP : WM_KEYDOWN, static_cast<WPARAM>(vk), lp);
}
// The keyboard's raw input, asked for once at the start and kept: delivered to this window whoever has the focus.
void KeysListen()
{
    RAWINPUTDEVICE dev = {};
    dev.usUsagePage = 0x01; dev.usUsage = 0x06;   // the keyboard
    dev.dwFlags = RIDEV_INPUTSINK; dev.hwndTarget = g_window;
    g_key_state[VK_CAPITAL] = static_cast<BYTE>(GetKeyState(VK_CAPITAL) & 1);
    g_key_state[VK_NUMLOCK] = static_cast<BYTE>(GetKeyState(VK_NUMLOCK) & 1);
    if (!RegisterRawInputDevices(&dev, 1, sizeof dev))
        Log("the keyboard's raw input could not be asked for (error %lu): no keys reach the panel, and there is no key record", GetLastError());
}
// The panel opens / closes: nothing is handed on as down from before / every key handed on as down is let go.
void PanelKeys(bool on)
{
    if (on) { memset(g_key_fed, 0, sizeof g_key_fed); return; }
    for (UINT vk = 1u; vk < 255u; ++vk)
        if (g_key_fed[vk]) { g_key_fed[vk] = false; (void)PostMessageW(g_window, WM_KEYUP, static_cast<WPARAM>(vk), static_cast<LPARAM>(0xC0000001u)); }
    BYTE none[256] = {};
    (void)SetKeyboardState(none);   // this thread's own keyboard state, used only while the panel takes keys
}

LRESULT CALLBACK WndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INPUT) { PanelKey(reinterpret_cast<HRAWINPUT>(lp)); return DefWindowProcW(w, msg, wp, lp); }
    if (msg == WM_CLOSE || msg == WM_DESTROY) { g_quit = true; return 0; }
    if (msg == WM_HOTKEY && wp == static_cast<WPARAM>(kHotkeyId)) { g_hotkey = 1; return 0; }
    if (msg == WM_MOUSEACTIVATE && !g_test_front) return MA_NOACTIVATE;   // a click never gives this window the focus, the open panel's neither
    if (msg == WM_SETCURSOR && g_panel && LOWORD(lp) == HTCLIENT) { SetCursor(nullptr); return TRUE; }   // the panel draws its own pointer
    return DefWindowProcW(w, msg, wp, lp);
}

// ---- The game's own camera for the frame generation on this side ----
// A game's own frame generation is told the camera of every frame (Streamline's sl::Constants: the projection, how
// the camera moved since the frame before, its position and axes, near / far / field of view). Nothing of that travels
// with a DLSS call, so an add-on here that makes frame generation out of this program's stand-in DLSS call (MFG
// Unlock's "Add frame generation") has to assume one: 60 degrees, never moving. The picture then ghosts more around
// things that move against what is behind them than the game's own frame generation does (2026-12-03, same settings).
//
// The game states the real block on its side, the MGPU Link add-on reads it there and sends it with each frame
// (mgpu_link_slot::cam_*). Here it is put into the sl::Constants that add-on hands to Streamline, on the way in:
// Streamline's exported slSetConstants is this program's function first (the export entry of sl.interposer.dll is
// pointed at a small jump here the moment the DLL is loaded, before anyone asks for the entry), which copies the
// struct, writes the game's camera over the assumed one and calls the real function. The add-on's files are not touched,
// and neither are Streamline's on disk. With the switch off (the panel, kept in mgpu.ini) none of it is set up.
typedef int (*SetConstantsFn)(const void *values, const void *frame, const void *viewport);
SetConstantsFn g_cam_real = nullptr;
volatile LONG g_cam_state = 0;                 // 0 not set up, 1 waiting for sl.interposer.dll, 2 in place, < 0 the step that failed
volatile LONG g_cam_late = 0;                  // sl.interposer.dll was already loaded when this program asked
bool g_cam_enable = true;                      // the panel's switch (main thread)
bool g_cam_wanted = true;                      // as the file had it at the start
extern bool g_nr;                              // see A GAME ADD-ON'S DLSS 5 THROUGH THE STAND-IN CALL
extern int g_nr_state, g_nr_white;
extern bool g_tm;                              // see AFTER TONE MAP
extern bool g_menu_fg;                         // see A MENU: FRAMES WITHOUT THE GAME'S VECTORS
// see THE HUD-LESS FRAME
extern bool g_hl_enable;
extern int g_menu_hold;
extern bool g_ui_auto;
extern bool g_hl_tiles;
extern bool g_sdrhdr_want;
extern int g_sdrhdr_level, g_sdrhdr_peak, g_sdrhdr_state;
void SdrHdrLevels(float *white, float *peak);
extern volatile LONG g_sdrhdr_win_white;
extern bool g_sdrhdr_tune_show;
extern int g_sdrhdr_tune_lift, g_sdrhdr_tune_mid, g_sdrhdr_tune_sat, g_sdrhdr_tune_dark;
extern unsigned g_sdrhdr_display_peak;
extern unsigned g_tile_act, g_tile_total, g_tile_bytes, g_tile_state, g_tile_whole;
extern bool g_ui_shadow;
extern int g_hud_find_show;
extern bool g_hud_find;
extern int g_find_state;
extern double g_find_share;
extern unsigned long long g_find_used_n, g_find_judged_n;
extern bool g_ptr_restore;
extern bool g_menu_hold_dirty;
extern int g_hl_state;
extern double g_hl_share;
extern unsigned long long g_hl_used_n, g_hl_refused_n, g_hl_tagged;
ID3D12Resource *g_hl_tag_res = nullptr;        // what is tagged as frame generation's HUD-less colour (main thread)
volatile LONG g_hl_tag_on = 0;                 // 1 while the stand-in of a frame that has it is evaluated
unsigned g_hl_tag_w = 0, g_hl_tag_h = 0, g_hl_tag_fmt = 0, g_hl_tag_type = 2u;   // 2 HUD-less colour, 23 UI colour and alpha
unsigned long long g_hl_tag_odd = 0;
// see HUD EDGES: a second tag beside the HUD-less colour - UI colour and alpha with the HUD widened (null: none)
ID3D12Resource *g_hl_tag2_res = nullptr;
unsigned g_ngx_copies = 0u;                    // see THE NGX CORE ALREADY HERE FIRST: copies of _nvngx.dll as last counted
int g_hud_edge = 0;                            // the panel's "HUD 경계 여유" in pixels (HostHudEdge, 0..50), 0 = off
bool g_hud_edge_show = false;                  // a test, typed into the file (HostHudEdgeShow=1): the widened HUD tinted magenta
extern int g_tm_state;
extern unsigned g_tm_tried_m;
volatile LONG g_cam_use = 0;                   // 1 while the stand-in of a frame that has the game's camera is evaluated
DWORD g_cam_thread = 0;
mgpu_link_slot g_cam_meta = {};                // that frame's (main thread, read by the hook on the same thread)
float g_cam_jit_sx = 1.0f, g_cam_jit_sy = 1.0f;   // the game's render size -> the stand-in's
unsigned long long g_cam_calls = 0, g_cam_put = 0, g_cam_odd = 0;
unsigned long long g_cam_frames_game = 0, g_cam_frames_none = 0, g_cam_frames_gap = 0;
unsigned char g_cam_first[456] = {}; bool g_cam_first_have = false;   // the first struct handed on, for one log line
float g_cam_first_was[10] = {};                // what that struct carried as it came: near far fov aspect, mvecScale x y, jitter x y, the game's mvecScale x y

int CamSetConstants(const void *values, const void *frame, const void *viewport)
{
    ++g_cam_calls;
    if (values == nullptr || g_cam_use == 0 || GetCurrentThreadId() != g_cam_thread) return g_cam_real(values, frame, viewport);
    // sl::Constants (sl_consts.h, Streamline 2.14): BaseStructure 32 bytes (next 8, structType GUID 16, structVersion 8),
    // 456 bytes in all for structVersion 1 and 2. Another struct or a later version goes through as it came.
    static const unsigned char kGuid[16] = { 0xd7, 0x5a, 0xd3, 0xdc, 0x4a, 0x4e, 0xad, 0x4b, 0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe };
    unsigned long long ver = 0;
    memcpy(&ver, static_cast<const unsigned char *>(values) + 24, 8);
    if (memcmp(static_cast<const unsigned char *>(values) + 8, kGuid, 16) != 0 || ver < 1ull || ver > 2ull)
    {
        ++g_cam_odd;
        return g_cam_real(values, frame, viewport);
    }
    alignas(8) unsigned char b[456];
    memcpy(b, values, sizeof b);
    const mgpu_link_slot &m = g_cam_meta;
    if (!g_cam_first_have)
    {
        memcpy(g_cam_first_was, b + 424, 16); memcpy(g_cam_first_was + 4, b + 360, 8); memcpy(g_cam_first_was + 6, b + 352, 8);
        g_cam_first_was[8] = m.cam_mvs_x; g_cam_first_was[9] = m.cam_mvs_y;
    }
    memcpy(b + 32, m.cam_v2c, 64);     // cameraViewToClip
    memcpy(b + 96, m.cam_c2v, 64);     // clipToCameraView        (clipToLensClip at 160 stays the identity)
    memcpy(b + 224, m.cam_c2p, 64);    // clipToPrevClip
    memcpy(b + 288, m.cam_p2c, 64);    // prevClipToClip
    const float jit[2] = { m.cam_jit_x * g_cam_jit_sx, m.cam_jit_y * g_cam_jit_sy };
    memcpy(b + 352, jit, 8);           // jitterOffset            (mvecScale at 360 and the pinhole offset at 368 stay)
    memcpy(b + 376, m.cam_pos, 12); memcpy(b + 388, m.cam_up, 12); memcpy(b + 400, m.cam_right, 12); memcpy(b + 412, m.cam_fwd, 12);
    memcpy(b + 424, &m.cam_near, 4); memcpy(b + 428, &m.cam_far, 4); memcpy(b + 432, &m.cam_fov, 4); memcpy(b + 436, &m.cam_aspect, 4);
    // What the game states about its vectors and depth (bytes 440..455). depthInverted (444) and reset (447) stay as
    // the stand-in has them: they are this program's own, from the add-on's frame data.
    memcpy(b + 440, m.cam_tail, 4);                                  // motionVectorsInvalidValue
    if (m.cam_tail[5] != 2) b[445] = m.cam_tail[5];                  // cameraMotionIncluded
    if (m.cam_tail[6] != 2) b[446] = m.cam_tail[6];                  // motionVectors3D
    b[448] = m.cam_tail[8]; b[449] = m.cam_tail[9]; b[450] = m.cam_tail[10];   // orthographicProjection, motionVectorsDilated, motionVectorsJittered
    if (ver >= 2ull && m.cam_ver >= 2u)
    {   // minRelativeLinearDepthObjectSeparation: the game's, unless something on this side has set its own (not the default 40)
        float here = 0.f; memcpy(&here, b + 452, 4);
        if (here == 40.0f) memcpy(b + 452, m.cam_tail + 12, 4);
    }
    if (!g_cam_first_have) { memcpy(g_cam_first, b, sizeof b); g_cam_first_have = true; }
    ++g_cam_put;
    return g_cam_real(b, frame, viewport);
}

// The export entry of slSetConstants in the freshly mapped sl.interposer.dll -> a jump to CamSetConstants. An export
// entry is a 32-bit offset from the DLL's base, so the jump sits in memory taken just above the DLL.
void CamReplaceExport(HMODULE module)
{
    if (g_cam_state == 2 || g_cam_state < 0) return;
    unsigned char *base = reinterpret_cast<unsigned char *>(module);
    const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) { g_cam_state = -1; return; }
    const IMAGE_NT_HEADERS64 *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) { g_cam_state = -1; return; }
    const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) { g_cam_state = -2; return; }
    const IMAGE_EXPORT_DIRECTORY *exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(base + dir.VirtualAddress);
    const DWORD *names = reinterpret_cast<const DWORD *>(base + exp->AddressOfNames);
    const WORD *ordinals = reinterpret_cast<const WORD *>(base + exp->AddressOfNameOrdinals);
    DWORD *functions = reinterpret_cast<DWORD *>(base + exp->AddressOfFunctions);
    DWORD *entry = nullptr;
    for (DWORD i = 0; i < exp->NumberOfNames; ++i)
        if (strcmp(reinterpret_cast<const char *>(base + names[i]), "slSetConstants") == 0)
        {
            if (ordinals[i] < exp->NumberOfFunctions) entry = &functions[ordinals[i]];
            break;
        }
    if (entry == nullptr) { g_cam_state = -3; return; }
    const DWORD rva = *entry;
    if (rva == 0 || (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size)) { g_cam_state = -4; return; }   // a forwarder
    // free memory above the DLL, within 2 GB of its base
    unsigned char *jump = nullptr;
    ULONG_PTR at = (reinterpret_cast<ULONG_PTR>(base) + nt->OptionalHeader.SizeOfImage + 0xFFFFu) & ~static_cast<ULONG_PTR>(0xFFFFu);
    const ULONG_PTR limit = reinterpret_cast<ULONG_PTR>(base) + 0x7FF00000u;
    for (int tries = 0; at < limit && tries < 4096 && jump == nullptr; ++tries)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (VirtualQuery(reinterpret_cast<void *>(at), &mbi, sizeof mbi) == 0) break;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= 0x10000u)
            jump = static_cast<unsigned char *>(VirtualAlloc(reinterpret_cast<void *>(at), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        if (jump == nullptr)
        {
            const ULONG_PTR next = (reinterpret_cast<ULONG_PTR>(mbi.BaseAddress) + mbi.RegionSize + 0xFFFFu) & ~static_cast<ULONG_PTR>(0xFFFFu);
            at = next > at ? next : at + 0x10000u;
        }
    }
    if (jump == nullptr) { g_cam_state = -5; return; }
    // mov rax, CamSetConstants ; jmp rax ; nops (whole plain instructions, for a program that hooks this entry in turn)
    const unsigned long long to = reinterpret_cast<unsigned long long>(&CamSetConstants);
    jump[0] = 0x48; jump[1] = 0xB8; memcpy(jump + 2, &to, 8); jump[10] = 0xFF; jump[11] = 0xE0;
    memset(jump + 12, 0x90, 52);
    DWORD old = 0;
    VirtualProtect(jump, 0x1000, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), jump, 64);
    g_cam_real = reinterpret_cast<SetConstantsFn>(base + rva);
    if (!VirtualProtect(entry, sizeof(DWORD), PAGE_READWRITE, &old)) { g_cam_state = -6; return; }
    *entry = static_cast<DWORD>(jump - base);
    DWORD back = 0;
    VirtualProtect(entry, sizeof(DWORD), old, &back);
    g_cam_state = 2;
}

// ---- WHAT FRAME GENERATION IS TOLD ON THIS SIDE (2026-12-05, for the HUD-less frame) ----
// The add-on that makes frames out of the stand-in call tags its inputs to Streamline (slSetTagForFrame, or slSetTag
// of older ones). Which buffers it tags, of what size, format and state, is what a HUD-less colour of this program's
// own has to be put beside - and it is not written anywhere but in those calls. Their two export entries are taken
// over the same way as slSetConstants above; the functions here only READ the tags (through ReadProcessMemory, so a
// layout that is not what the headers say costs nothing but the reading) and pass the call on untouched. The main
// loop writes what was seen to the log. Layouts: sl_core_types.h of Streamline 2.14.16 (ResourceTag: resource +32,
// type +40, lifecycle +44, extent +48; Resource: type +32 (1 byte), native +40, state +64, width +68, height +72,
// nativeFormat +76).
typedef int (*TagForFrameFn)(const void *frame, const void *viewport, const void *tags, unsigned count, void *cmd);
typedef int (*TagFn)(const void *viewport, const void *tags, unsigned count, void *cmd);
TagForFrameFn g_tag_real_ff = nullptr;
TagFn g_tag_real = nullptr;
volatile LONG g_tag_state_ff = 0, g_tag_state = 0;   // 2 in place, < 0 the step that failed, 0 not tried
struct TagSeen
{
    unsigned type, life, res_type, state, w, h, fmt, ext[4];
    unsigned long long native, calls;
    unsigned desc_ok, desc_w, desc_h, desc_fmt, desc_flags;
    unsigned via, in_call, with_list, stride;
    DWORD thread;
    bool said;
};
TagSeen g_tag_seen[24] = {};
unsigned g_tag_seen_n = 0;
unsigned long long g_tag_calls = 0, g_tag_unread = 0;
SRWLOCK g_tag_lock = SRWLOCK_INIT;

bool TagRead(const void *from, void *to, size_t bytes)
{
    SIZE_T got = 0;
    return from != nullptr && ReadProcessMemory(GetCurrentProcess(), from, to, bytes, &got) && got == bytes;
}

void TagSee(const void *tags, unsigned count, void *cmd, unsigned via)
{
    static const unsigned char kTagGuid[16] = { 0xAD, 0x5A, 0x6A, 0x4C, 0x45, 0xB4, 0x6C, 0x49, 0x87, 0xFF, 0x1A, 0xF3, 0x84, 0x5B, 0xE6, 0x53 };
    AcquireSRWLockExclusive(&g_tag_lock);
    ++g_tag_calls;
    if (tags != nullptr && count != 0u && count <= 64u)
    {
        // the distance from one tag to the next: measured (the next tag's own GUID), 64 bytes if there is one tag only
        unsigned stride = 64u;
        if (count > 1u)
        {
            stride = 0u;
            for (unsigned d = 48u; d <= 160u && stride == 0u; d += 8u)
            {
                unsigned char g[16];
                if (TagRead(static_cast<const unsigned char *>(tags) + d + 8, g, 16) && memcmp(g, kTagGuid, 16) == 0) stride = d;
            }
        }
        for (unsigned i = 0; i < count && stride != 0u; ++i)
        {
            unsigned char t[64];
            const unsigned char *at = static_cast<const unsigned char *>(tags) + static_cast<size_t>(i) * stride;
            if (!TagRead(at, t, sizeof t) || memcmp(t + 8, kTagGuid, 16) != 0) { ++g_tag_unread; continue; }
            TagSeen now = {};
            memcpy(&now.type, t + 40, 4); memcpy(&now.life, t + 44, 4); memcpy(now.ext, t + 48, 16);
            const void *res = nullptr; memcpy(&res, t + 32, 8);
            unsigned char r[80];
            if (res != nullptr && TagRead(res, r, sizeof r))
            {
                now.res_type = r[32];
                memcpy(&now.native, r + 40, 8); memcpy(&now.state, r + 64, 4);
                memcpy(&now.w, r + 68, 4); memcpy(&now.h, r + 72, 4); memcpy(&now.fmt, r + 76, 4);
            }
            TagSeen *e = nullptr;
            for (unsigned k = 0; k < g_tag_seen_n; ++k) if (g_tag_seen[k].type == now.type) { e = &g_tag_seen[k]; break; }
            if (e == nullptr && g_tag_seen_n < 24u) { e = &g_tag_seen[g_tag_seen_n++]; e->type = now.type; e->calls = 0; e->said = false; e->native = 0; }
            if (e == nullptr) continue;
            ++e->calls;
            const bool shape = e->w != now.w || e->h != now.h || e->fmt != now.fmt || e->state != now.state || e->life != now.life || e->res_type != now.res_type;
            if (e->calls == 1ull || shape)
            {   // a new buffer type, or one whose size, format or state changed (another resource of the same shape is not said again)
                const unsigned long long calls = e->calls;
                *e = now; e->calls = calls; e->said = false;
                e->via = via; e->in_call = count; e->with_list = cmd != nullptr ? 1u : 0u; e->stride = stride; e->thread = GetCurrentThreadId();
                void *vt = nullptr, *fn = nullptr;
                if (now.res_type == 0u && now.native != 0ull && TagRead(reinterpret_cast<const void *>(now.native), &vt, 8) && TagRead(vt, &fn, 8))
                {
                    const D3D12_RESOURCE_DESC d = reinterpret_cast<ID3D12Resource *>(now.native)->GetDesc();
                    e->desc_ok = 1u; e->desc_w = static_cast<unsigned>(d.Width); e->desc_h = d.Height;
                    e->desc_fmt = static_cast<unsigned>(d.Format); e->desc_flags = static_cast<unsigned>(d.Flags);
                }
            }
            else e->native = now.native;
        }
        if (stride == 0u) g_tag_unread += count;
    }
    ReleaseSRWLockExclusive(&g_tag_lock);
}

// see THE HUD-LESS FRAME: while the stand-in of a frame that has it is evaluated, on this program's own thread, the tags
// the add-on hands Streamline get one more - the HUD-less colour (BufferType 2), this program's texture, readable
// (PIXEL | NON_PIXEL_SHADER_RESOURCE) and valid until the present (lifecycle 1: Streamline reads it there, after the
// frame's last pass). Layouts as sl_core_types.h of Streamline 2.14.16 has them: ResourceTag 64 bytes (resource +32,
// type +40, lifecycle +44, extent +48: zero = the whole texture); Resource 112 (type +32, native +40, state +64,
// width +68, height +72, nativeFormat +76, mipLevels +80, arrayLayers +84). Returns the count to hand on, with the
// tags in `out` (or 0: hand on the caller's as they are).
unsigned TagWithHudLess(const void *tags, unsigned count, unsigned char *out, size_t out_bytes)
{
    static const unsigned char kTagGuid[16] = { 0xAD, 0x5A, 0x6A, 0x4C, 0x45, 0xB4, 0x6C, 0x49, 0x87, 0xFF, 0x1A, 0xF3, 0x84, 0x5B, 0xE6, 0x53 };
    static const unsigned char kResGuid[16] = { 0xCF, 0x70, 0x9D, 0x3A, 0x18, 0x24, 0x72, 0x4B, 0x83, 0x91, 0x13, 0xF8, 0x72, 0x1C, 0x72, 0x61 };
    alignas(8) static unsigned char res[112], res2[112];
    if (g_hl_tag_on == 0 || g_hl_tag_res == nullptr || GetCurrentThreadId() != g_cam_thread) return 0u;
    if (tags == nullptr || count == 0u || static_cast<size_t>(count + 2u) * 64u > out_bytes) return 0u;
    if (!TagRead(tags, out, static_cast<size_t>(count) * 64u)) { ++g_hl_tag_odd; return 0u; }
    for (unsigned i = 0; i < count; ++i)
    {
        unsigned type = 0;
        memcpy(&type, out + i * 64u + 40u, 4);
        if (memcmp(out + i * 64u + 8u, kTagGuid, 16) != 0) { ++g_hl_tag_odd; return 0u; }   // not 64 bytes apart: left alone
        if (type != g_hl_tag_type) continue;
        // AN EMPTY ONE IS NONE (2026-12-24): MFG Unlock 1.13.0 tells a HUD-less colour with no texture in every call (1.12.2
        // did not). Taken for "it has one already", it kept this program's own out: Crimson Desert's HUD-less frame would
        // not have been told any more. An empty one gives its place up; one with a texture stays, as before.
        const void *there = nullptr;
        void *tex = nullptr;
        memcpy(&there, out + i * 64u + 32u, 8);
        if (there != nullptr && (!TagRead(static_cast<const unsigned char *>(there) + 40, &tex, 8) || tex != nullptr)) return 0u;
        memmove(out + i * 64u, out + (i + 1u) * 64u, static_cast<size_t>(count - i - 1u) * 64u);
        --count; --i;
    }
    // see HUD EDGES: the second, unless the add-on's own tags have one of its type
    bool second = g_hl_tag2_res != nullptr && g_hl_tag_type != 23u;
    for (unsigned i = 0; i < count && second; ++i)
    {
        unsigned type = 0;
        memcpy(&type, out + i * 64u + 40u, 4);
        if (type == 23u) second = false;
    }
    memset(res, 0, sizeof res);
    memcpy(res + 8, kResGuid, 16);
    const unsigned long long ver = 1ull;
    memcpy(res + 24, &ver, 8);
    res[32] = 0;                                                             // eTex2d
    void *native = g_hl_tag_res;
    memcpy(res + 40, &native, 8);
    const unsigned state = static_cast<unsigned>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    const unsigned one = 1u;
    memcpy(res + 64, &state, 4); memcpy(res + 68, &g_hl_tag_w, 4); memcpy(res + 72, &g_hl_tag_h, 4); memcpy(res + 76, &g_hl_tag_fmt, 4);
    memcpy(res + 80, &one, 4); memcpy(res + 84, &one, 4);
    unsigned char *t = out + static_cast<size_t>(count) * 64u;
    memset(t, 0, 64);
    memcpy(t + 8, kTagGuid, 16);
    memcpy(t + 24, &ver, 8);
    void *rp = res;
    memcpy(t + 32, &rp, 8);
    const unsigned type = g_hl_tag_type, life = 1u;
    memcpy(t + 40, &type, 4); memcpy(t + 44, &life, 4);
    ++g_hl_tagged;
    if (!second) return count + 1u;
    memcpy(res2, res, sizeof res2);
    void *native2 = g_hl_tag2_res;
    memcpy(res2 + 40, &native2, 8);
    const unsigned fmt2 = static_cast<unsigned>(DXGI_FORMAT_R16G16B16A16_UNORM), type2 = 23u;
    memcpy(res2 + 76, &fmt2, 4);
    unsigned char *t2 = out + static_cast<size_t>(count + 1u) * 64u;
    memcpy(t2, t, 64);
    void *rp2 = res2;
    memcpy(t2 + 32, &rp2, 8);
    memcpy(t2 + 40, &type2, 4);
    return count + 2u;
}
int TagForFrame(const void *frame, const void *viewport, const void *tags, unsigned count, void *cmd)
{
    TagSee(tags, count, cmd, 1u);
    alignas(8) unsigned char more[18 * 64];
    const unsigned n = TagWithHudLess(tags, count, more, sizeof more);
    if (n != 0u) return g_tag_real_ff(frame, viewport, more, n, cmd);
    return g_tag_real_ff(frame, viewport, tags, count, cmd);
}
int TagPlain(const void *viewport, const void *tags, unsigned count, void *cmd)
{
    TagSee(tags, count, cmd, 2u);
    alignas(8) unsigned char more[18 * 64];
    const unsigned n = TagWithHudLess(tags, count, more, sizeof more);
    if (n != 0u) return g_tag_real(viewport, more, n, cmd);
    return g_tag_real(viewport, tags, count, cmd);
}

// One export entry of a freshly mapped DLL -> a jump to `to` (see CamReplaceExport: the same steps, for any name).
// Returns 2, or the negative number of the step that failed.
LONG TagReplaceExport(HMODULE module, const char *name, const void *to, void **real)
{
    unsigned char *base = reinterpret_cast<unsigned char *>(module);
    const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return -1;
    const IMAGE_NT_HEADERS64 *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return -1;
    const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return -2;
    const IMAGE_EXPORT_DIRECTORY *exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(base + dir.VirtualAddress);
    const DWORD *names = reinterpret_cast<const DWORD *>(base + exp->AddressOfNames);
    const WORD *ordinals = reinterpret_cast<const WORD *>(base + exp->AddressOfNameOrdinals);
    DWORD *functions = reinterpret_cast<DWORD *>(base + exp->AddressOfFunctions);
    DWORD *entry = nullptr;
    for (DWORD i = 0; i < exp->NumberOfNames; ++i)
        if (strcmp(reinterpret_cast<const char *>(base + names[i]), name) == 0)
        {
            if (ordinals[i] < exp->NumberOfFunctions) entry = &functions[ordinals[i]];
            break;
        }
    if (entry == nullptr) return -3;
    const DWORD rva = *entry;
    if (rva == 0 || (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size)) return -4;   // a forwarder
    unsigned char *jump = nullptr;
    ULONG_PTR at = (reinterpret_cast<ULONG_PTR>(base) + nt->OptionalHeader.SizeOfImage + 0xFFFFu) & ~static_cast<ULONG_PTR>(0xFFFFu);
    const ULONG_PTR limit = reinterpret_cast<ULONG_PTR>(base) + 0x7FF00000u;
    for (int tries = 0; at < limit && tries < 4096 && jump == nullptr; ++tries)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (VirtualQuery(reinterpret_cast<void *>(at), &mbi, sizeof mbi) == 0) break;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= 0x10000u)
            jump = static_cast<unsigned char *>(VirtualAlloc(reinterpret_cast<void *>(at), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        if (jump == nullptr)
        {
            const ULONG_PTR next = (reinterpret_cast<ULONG_PTR>(mbi.BaseAddress) + mbi.RegionSize + 0xFFFFu) & ~static_cast<ULONG_PTR>(0xFFFFu);
            at = next > at ? next : at + 0x10000u;
        }
    }
    if (jump == nullptr) return -5;
    const unsigned long long target = reinterpret_cast<unsigned long long>(to);
    jump[0] = 0x48; jump[1] = 0xB8; memcpy(jump + 2, &target, 8); jump[10] = 0xFF; jump[11] = 0xE0;   // mov rax, to ; jmp rax
    memset(jump + 12, 0x90, 52);
    DWORD old = 0;
    VirtualProtect(jump, 0x1000, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), jump, 64);
    *real = base + rva;
    if (!VirtualProtect(entry, sizeof(DWORD), PAGE_READWRITE, &old)) return -6;
    *entry = static_cast<DWORD>(jump - base);
    DWORD back = 0;
    VirtualProtect(entry, sizeof(DWORD), old, &back);
    return 2;
}
// NO LOG FILES OF STREAMLINE'S (2026-12-06): MFG Unlock starts Streamline on this side with a folder for its logs -
// sl.log, and NGX's nvngx_dlss*_*.log in MFGUnlock-Streamline, with paths of the player's PC in them. Its slInit is
// handed the same Preferences with no such folder (Streamline: "nullptr disables logging to a file") and logging off.
// Layout as sl_core_types.h of Streamline 2.14 has it: BaseStructure 32 bytes (next, the type's GUID, version),
// logLevel +36, pathToLogsAndData +56, 144 bytes in all. Not Preferences by its GUID: handed on as it is.
// HostSlLog=1 in mgpu.ini: left alone.
int IniGet(const wchar_t *key, int fallback);   // ONE SETTINGS FILE, below
using SlInitFn = int (*)(const void *pref, unsigned long long sdk);
SlInitFn g_slinit_real = nullptr;
LONG g_slinit_state = 0;
int SlInitQuiet(const void *pref, unsigned long long sdk)
{
    static const unsigned char kPrefGuid[16] = { 0x65, 0x09, 0xA1, 0x1C, 0x8E, 0xBF, 0x2B, 0x43, 0x8D, 0xA1, 0x67, 0x16, 0xD8, 0x79, 0xFB, 0x14 };
    alignas(16) unsigned char copy[144];
    if (pref != nullptr && IniGet(L"HostSlLog", 0) == 0 && memcmp(static_cast<const unsigned char *>(pref) + 8, kPrefGuid, 16) == 0)
    {
        memcpy(copy, pref, sizeof copy);
        const unsigned off = 0u;
        memcpy(copy + 36, &off, 4);
        void *none = nullptr;
        memcpy(copy + 56, &none, 8);
        Log("Streamline on this side: started with no log files (sl.log, nvngx_*.log; HostSlLog=1 in mgpu.ini keeps them)");
        return g_slinit_real(copy, sdk);
    }
    return g_slinit_real(pref, sdk);
}
void TagReplaceExports(HMODULE module)
{
    if (g_slinit_state == 0) g_slinit_state = TagReplaceExport(module, "slInit", reinterpret_cast<const void *>(&SlInitQuiet), reinterpret_cast<void **>(&g_slinit_real));
    if (g_tag_state_ff == 0) g_tag_state_ff = TagReplaceExport(module, "slSetTagForFrame", reinterpret_cast<const void *>(&TagForFrame), reinterpret_cast<void **>(&g_tag_real_ff));
    if (g_tag_state == 0) g_tag_state = TagReplaceExport(module, "slSetTag", reinterpret_cast<const void *>(&TagPlain), reinterpret_cast<void **>(&g_tag_real));
}
const char *TagName(unsigned type)
{
    switch (type)
    {
    case 0u: return "Depth"; case 1u: return "MotionVectors"; case 2u: return "HUDLessColor"; case 3u: return "ScalingInputColor";
    case 4u: return "ScalingOutputColor"; case 23u: return "UIColorAndAlpha"; case 48u: return "HiResDepth"; case 49u: return "LinearDepth";
    case 53u: return "Backbuffer"; case 54u: return "NoWarpMask"; default: return "another type";
    }
}
// main loop, with its report: what is new since the last one
void TagReport()
{
    static LONG said_ff = 0, said_plain = 0;
    static unsigned long long said_calls = 0;
    if (g_tag_state_ff != said_ff || g_tag_state != said_plain)
    {
        said_ff = g_tag_state_ff; said_plain = g_tag_state;
        Log("frame generation's tags: listening at Streamline's slSetTagForFrame (%s, %ld) and slSetTag (%s, %ld) on this side",
            said_ff == 2 ? "in place" : "not in place", said_ff, said_plain == 2 ? "in place" : "not in place", said_plain);
    }
    TagSeen copy[24]; unsigned n = 0; unsigned long long calls = 0, unread = 0;
    AcquireSRWLockExclusive(&g_tag_lock);
    n = g_tag_seen_n; calls = g_tag_calls; unread = g_tag_unread;
    for (unsigned k = 0; k < n; ++k) { copy[k] = g_tag_seen[k]; g_tag_seen[k].said = true; }
    ReleaseSRWLockExclusive(&g_tag_lock);
    bool any = false;
    for (unsigned k = 0; k < n; ++k)
    {
        const TagSeen &e = copy[k];
        if (e.said) continue;
        any = true;
        Log("frame generation's tags: %s (type %u) | resource %ux%u format %u state 0x%X, lifecycle %u (0 now only, 1 until present, 2 until evaluate), "
            "area %u,%u %ux%u, resource type %u | the texture itself: %s %ux%u format %u flags 0x%X | by %s, %u tag(s) in that call, %s a command list, "
            "tag size %u bytes, thread %lu%s | told %llu time(s)",
            TagName(e.type), e.type, e.w, e.h, e.fmt, e.state, e.life, e.ext[1], e.ext[0], e.ext[2], e.ext[3], e.res_type,
            e.desc_ok ? "read:" : "not read", e.desc_w, e.desc_h, e.desc_fmt, e.desc_flags,
            e.via == 1u ? "slSetTagForFrame" : "slSetTag", e.in_call, e.with_list ? "with" : "without", e.stride,
            static_cast<unsigned long>(e.thread), e.thread == g_cam_thread ? " (this program's own)" : " (another thread)", e.calls);
    }
    if (any || (calls != 0ull && said_calls == 0ull) )
    {
        char types[400] = ""; size_t at = 0;
        for (unsigned k = 0; k < n && at + 40 < sizeof types; ++k)
            at += static_cast<size_t>(snprintf(types + at, sizeof types - at, "%s%u x%llu", k ? ", " : "", copy[k].type, copy[k].calls));
        Log("frame generation's tags: %llu tagging call(s) so far, tags not readable %llu | buffer types told and how often: %s | NO HUDLessColor (type 2) "
            "in that list means frame generation works from the finished frame alone, HUD included", calls, unread, types[0] ? types : "none");
        said_calls = calls;
    }
}

// ntdll tells of every DLL the moment it is mapped, before its loader returns to whoever asked for it.
struct CamUStr { USHORT Length, MaximumLength; PWSTR Buffer; };
struct CamLoaded { ULONG Flags; const CamUStr *FullDllName; const CamUStr *BaseDllName; PVOID DllBase; ULONG SizeOfImage; };
VOID CALLBACK CamDllNote(ULONG reason, const void *data, PVOID)
{
    if (reason != 1u || data == nullptr) return;   // 1 = loaded
    const CamLoaded *d = static_cast<const CamLoaded *>(data);
    static const wchar_t kName[] = L"sl.interposer.dll";
    const size_t n = sizeof(kName) / sizeof(wchar_t) - 1;
    if (d->BaseDllName == nullptr || d->BaseDllName->Buffer == nullptr || d->BaseDllName->Length != n * sizeof(wchar_t)) return;
    if (_wcsnicmp(d->BaseDllName->Buffer, kName, n) != 0) return;
    CamReplaceExport(static_cast<HMODULE>(d->DllBase));
    TagReplaceExports(static_cast<HMODULE>(d->DllBase));
}

void CamSetUp()
{
    g_cam_thread = GetCurrentThreadId();
    if (HMODULE have = GetModuleHandleW(L"sl.interposer.dll"))
    {   // already there: whoever loaded it may have its entry by now
        g_cam_late = 1;
        CamReplaceExport(have);
        TagReplaceExports(have);
        return;
    }
    using RegisterFn = LONG(NTAPI *)(ULONG, VOID(CALLBACK *)(ULONG, const void *, PVOID), PVOID, PVOID *);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    const RegisterFn reg = nt ? reinterpret_cast<RegisterFn>(GetProcAddress(nt, "LdrRegisterDllNotification")) : nullptr;
    static PVOID cookie = nullptr;
    if (reg == nullptr || reg(0, CamDllNote, nullptr, &cookie) != 0) { g_cam_state = -7; return; }
    g_cam_state = 1;
}

// ---- ONE SETTINGS FILE (2026-12-05) ----
// This program's own switches are kept in the add-on's file, mgpu.ini in the game folder (the folder above this
// program's), as Host... keys in its one section - one file for both sides. Windows' own .ini functions read and write
// single keys there and leave the rest of the file as it is. Until that day they were in mgpu_host.cfg beside this
// program: that file is read once more, its values written to mgpu.ini, and removed.
std::wstring CamFile() { return SelfFolder() + L"..\\mgpu.ini"; }
int IniGet(const wchar_t *key, int fallback)
{
    return static_cast<int>(GetPrivateProfileIntW(L"MGPU", key, fallback, CamFile().c_str()));
}
// THE FILE SHARED WITH THE ADD-ON (2026-12-13, Cyberpunk 2077): the add-on writes the same mgpu.ini (its own keys, read,
// changed and put back as a whole). One switch of the panel made both write at once, and the add-on's copy - read while
// this side rewrote the file - replaced it with one key. Now both write under one named mutex (the add-on's
// gpu1_context.cpp: MgpuIniLock, the same name).
struct MgpuIniLock   // see THE FILE SHARED WITH THE OUTPUT PROGRAM: one writer of mgpu.ini at a time, across both programs
{
    HANDLE m = nullptr;
    MgpuIniLock()
    {
        m = CreateMutexW(nullptr, FALSE, L"Local\\MGPU_Link_mgpu_ini");
        if (m == nullptr) return;
        const DWORD w = WaitForSingleObject(m, 3000);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) { CloseHandle(m); m = nullptr; }
    }
    ~MgpuIniLock() { if (m != nullptr) { ReleaseMutex(m); CloseHandle(m); } }
    MgpuIniLock(const MgpuIniLock &) = delete;
    MgpuIniLock &operator=(const MgpuIniLock &) = delete;
};
void IniSet(const wchar_t *key, int value)
{
    MgpuIniLock lock;
    wchar_t text[16] = {};
    swprintf(text, 16, L"%d", value);
    WritePrivateProfileStringW(L"MGPU", key, text, CamFile().c_str());
}
// ---- NEVER FASTER THAN THE DISPLAY (2026-12-05) ----
// The game is held at a rate (the add-on's wait at its simulation start), but its frames do not arrive evenly: each
// takes a little longer or shorter to render than the one before (1 to 3 ms either way at 39 fps). Frame generation
// puts N frames on the display per frame shown here, so two frames 22.6 ms apart with x3 are 133 frames a second for
// that moment: above a 120 Hz display's range, where variable refresh ends and the picture tears (seen: the on-screen
// figure at 122 with tearing, the game held at 39.5).
// So a frame that comes sooner after the one before than N display refreshes take is kept back until that time has
// passed (never longer than kEvenMaxMs; the frame's own GPU work is already running meanwhile). A frame that comes late
// is shown at once. This only works while the game's rate leaves room: N frames at the game's rate have to be below the
// display's rate, or every frame would wait longer than the one before; then nothing is held and the panel says so.
// The cost: a frame that rendered faster than its neighbours loses that head start (about a millisecond on average).
// The switch is in the panel (Game frame rate), kept in mgpu.ini.
// TAKEN OUT (2026-12-12, asked for: "take it out, or make it never go over"). With an RTX 5080 as the output card and
// the game held at 38 by the panel, it held almost nothing (the ceiling stayed at 118, above the game's 114), and the
// tearing at the bottom of the picture came all the same: the 122 on the counter is the GENERATED frames bunching up,
// and their timing is frame generation's (Streamline's), not this program's - no wait here can promise it. The one way
// that does is V-Sync (the panel's, or the driver's for mgpu_host.exe; 2026-12-11: no frame slipped, at a cost in
// latency). So the switch and its ceiling are gone from the panel; HostEven / HostCeiling in an older mgpu.ini are not
// read; the code below stays, held off, and the log still counts the generated frames that slipped.
bool g_even_enable = false;
// V-SYNC (2026-12-05, the same day). With the wait above in place and working (11362 of 59697 frames held, the calls
// never closer than 25.126 ms) the figure still reached 122 with tearing now and then. Two things were left: frames more
// than the longest wait too soon (5 ms then: after one slow frame the next comes that much sooner), and the pacing of
// the generated frames, which is not this program's (Streamline's, with the driver's flip metering). Streamline's log
// shows what it works with: "VSync enabled is 0, DRS VSync mode is App-Controlled", and "VSync with FG: supported".
// So the switch that belongs here is the application's own V-Sync: Present with a sync interval of 1 and without the
// tearing flag. On a variable-refresh display that does not hold frames below the display's rate; it only keeps one
// that comes too soon until the display can take it, instead of tearing. Off unless ticked in the panel (it is not
// tried on this setup yet): it takes effect at once, and is kept in mgpu.ini.
bool g_vsync = false;
const double kEvenMaxMs = 10.0;       // never held longer than this (5 until 2026-12-05: a frame after a slow one came sooner than that)
// THE CEILING AND THE FRAME AFTER A SLOW ONE (2026-12-05, 70 minutes of play read back). The wait worked (22% of the
// frames held, 0.15 ms a frame on average) and the tearing still came about once in four minutes: in each of those
// moments one frame had taken 10 to 20 ms longer to render than the rest, and the frame after it - rendered in the
// normal time - arrived that much too soon. Kept back for all of it, that frame and every one after it would run late
// until the lost time is made up at a fraction of a millisecond per frame: a second of extra latency after each slow
// frame. So a frame that comes more than kEvenDropMs too soon is LEFT OUT instead (counted with the skipped ones; the
// vectors of the next frame are stretched over the gap as for any frame left out): the frame after it is on time.
// The most frames a second let onto the display is the panel's ("ceiling"): the display's rate less a sixtieth unless
// set (118 on 120 Hz). The closer to the display's rate, the less room the generated frames have between them.
const double kEvenDropMs = 6.0;
int g_even_fps100 = 0;                // the ceiling in hundredths of a frame a second; 0 = the display's rate x 59/60
double g_even_ceiling = 0.0;          // the ceiling in use (for the panel)
unsigned g_even_dropped_n = 0;
int g_even_state = 0;                 // for the panel: 0 not known yet, 1 active, 2 the game's rate leaves no room, 3 switched off
double g_even_min_ms = 0.0, g_even_room_fps = 0.0, g_even_mean_ms = 0.0;
unsigned g_even_early_n = 0, g_even_held_n = 0, g_even_frames_n = 0;   // the last report's window

void CamSave(bool on);
bool CamLoad()
{
    bool on = true;
    const std::wstring old = SelfFolder() + L"mgpu_host.cfg";
    if (IniGet(L"HostCamera", -1) < 0)
    {   // not in mgpu.ini yet: the old file once more, if there is one, and everything into mgpu.ini
        if (FILE *f = _wfsopen(old.c_str(), L"r", _SH_DENYNO))
        {
            char line[64] = {};
            while (fgets(line, sizeof line, f) != nullptr)
            {
                if (strncmp(line, "camera=", 7) == 0) on = atoi(line + 7) != 0;
                else if (strncmp(line, "vsync=", 6) == 0) g_vsync = atoi(line + 6) != 0;
                else if (strncmp(line, "relay=", 6) == 0) g_nr = atoi(line + 6) != 0;
                else if (strncmp(line, "relay_white=", 12) == 0) g_nr_white = atoi(line + 12);
                else if (strncmp(line, "tonemap=", 8) == 0) g_tm = atoi(line + 8) != 0;
            }
            fclose(f);
        }
        CamSave(on);
    }
    else
    {
        on = IniGet(L"HostCamera", 1) != 0;
        g_vsync = IniGet(L"HostVsync", g_vsync ? 1 : 0) != 0;
        g_nr = IniGet(L"HostRelay", g_nr ? 1 : 0) != 0;
        g_nr_white = IniGet(L"HostRelayWhite", 200);
        g_tm = IniGet(L"HostToneMap", g_tm ? 1 : 0) != 0;
        g_menu_fg = IniGet(L"HostMenuFg", 1) != 0;   // absent (a file from before 2026-12-05): on
        g_hl_enable = IniGet(L"HostHudLess", 1) != 0;
        g_hud_edge = IniGet(L"HostHudEdge", 0);
        if (g_hud_edge < 0) g_hud_edge = 0;
        if (g_hud_edge > 50) g_hud_edge = 50;
        g_hud_edge_show = IniGet(L"HostHudEdgeShow", 0) != 0;
    }
    // The 2 pixels around the HUD are part of the HUD switch now (2026-12-09, asked for: fewer HUD switches): always
    // with the layer way. The old key HostUiShadow is not read any more (0 in every file the panel wrote);
    // HostUiExact=1, typed into the file, takes the HUD's own pixels alone as before.
    g_ui_shadow = IniGet(L"HostUiExact", 0) == 0;
    // THE HUD REGION IN TILES is part of the HUD switch now (2026-12-09, asked for: fewer HUD switches). The old key
    // HostHudTiles is not read any more (it stands at 0 in every file the panel wrote). HostHudWhole=1, typed into the
    // file, takes the region whole as before.
    g_hl_tiles = IniGet(L"HostHudWhole", 0) == 0;
    g_hud_find_show = IniGet(L"HostHudFindShow", 0);   // a test, typed into the file: the found HUD tinted magenta on the picture
    g_sdrhdr_want = IniGet(L"HostSdrHdr", 0) != 0;
    g_sdrhdr_level = IniGet(L"HostSdrHdrLevel", 50);
    if (g_sdrhdr_level < 0) g_sdrhdr_level = 0; if (g_sdrhdr_level > 100) g_sdrhdr_level = 100;
    // HostSdrHdrPeak and HostSdrHdrWhite (the first build's two sliders) are NOT read any more: a file that still had
    // HostSdrHdrPeak=100 from that build held the bright end under the picture's white, and the one slider did nothing
    // (2026-12-08, the user's file). The bright end's limit is the display's own.
    g_sdrhdr_peak = 0;
    g_ui_auto = IniGet(L"LinkUiAuto", 0) != 0;   // the add-on's own key (it writes it when the switch is moved)
    // ONE SWITCH for a game that is not on the list (2026-12-09): the layer found by itself (the add-on, LinkUiAuto) and
    // the HUD found by what stays on the screen (this program, HostHudFind). A file from before has only the first.
    g_hud_find = IniGet(L"HostHudFind", g_ui_auto ? 1 : 0) != 0;
    g_ptr_restore = IniGet(L"PtrRestore", 1) != 0;   // the add-on's own key as well
    if (g_even_fps100 < 2000 || g_even_fps100 > 100000) g_even_fps100 = 0;
    if (g_nr_white < 40 || g_nr_white > 1000) g_nr_white = 200;
    // the old file goes once its values can be read back from mgpu.ini
    if (IniGet(L"HostCamera", -1) >= 0) DeleteFileW(old.c_str());
    return on;
}
void CamSave(bool on)
{
    MgpuIniLock lock;   // the whole set at once (the mutex is the same thread's again in each IniSet)
    IniSet(L"HostCamera", on ? 1 : 0);
    IniSet(L"HostVsync", g_vsync ? 1 : 0);
    IniSet(L"HostRelay", g_nr ? 1 : 0);
    IniSet(L"HostRelayWhite", g_nr_white);
    IniSet(L"HostToneMap", g_tm ? 1 : 0);
    IniSet(L"HostMenuFg", g_menu_fg ? 1 : 0);
    IniSet(L"HostHudLess", g_hl_enable ? 1 : 0);
    IniSet(L"HostHudEdge", g_hud_edge);
    IniSet(L"HostHudFind", g_hud_find ? 1 : 0);
    IniSet(L"HostSdrHdr", g_sdrhdr_want ? 1 : 0);
    IniSet(L"HostSdrHdrLevel", g_sdrhdr_level);
}

// The game's vectors at the depth's size (nearest texel, values untouched), as a game's own frame generation gets
// them: one size for both. The bridge does the same for its own generator (FGMvFit).
const char kShader[] = R"(
Texture2D<float2> src : register(t0);
RWTexture2D<float2> dst : register(u0);
cbuffer C : register(b0) { uint sw; uint sh; uint dw; uint dh; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dw || id.y >= dh) return;
  uint2 p = uint2((id.x * 2 + 1) * sw / (dw * 2), (id.y * 2 + 1) * sh / (dh * 2));
  p = min(p, uint2(sw - 1, sh - 1));
  dst[id.xy] = src.Load(int3(p, 0));
}
)";

void MakeTexture(ID3D12Device *device, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                 D3D12_RESOURCE_STATES state, ID3D12Resource **out, const char *what)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(out)), what);
}

// Is this window there to be seen on the display `screen`: visible, not minimised, of some size, on that display, and
// not cloaked (DWM hides a cloaked window though it calls itself visible; dwmapi.dll is asked by name, it is not linked).
// `why` (may be null): 1 not visible, 2 minimised, 3 no size, 4 not on the display, 5 cloaked; 0 = seen.
// ON THE DISPLAY (2026-12-09): a window MAXIMISED on the display next to this one reaches a few pixels over the edge
// (its sizing border, 8 at 100 %), and "any overlap" took it for a window on this display - while the same window not
// maximised was not. On this display now means: at least 32 pixels of it each way, or at least half of the window.
bool WindowSeen(HWND wnd, const RECT &screen, int *why)
{
    int w = 0;
    RECT r = {}, x = {};
    if (!IsWindowVisible(wnd)) w = 1;
    else if (IsIconic(wnd)) w = 2;
    else if (!GetWindowRect(wnd, &r) || r.right - r.left < 8 || r.bottom - r.top < 8) w = 3;
    else if (!IntersectRect(&x, &r, &screen)) w = 4;
    else if (!(x.right - x.left >= 32 && x.bottom - x.top >= 32) &&
             2ll * (x.right - x.left) * (x.bottom - x.top) < static_cast<long long>(r.right - r.left) * (r.bottom - r.top)) w = 4;
    else
    {
        typedef HRESULT (WINAPI *attr_fn)(HWND, DWORD, PVOID, DWORD);
        static attr_fn attr = nullptr;
        static bool tried = false;
        if (!tried)
        {
            tried = true;
            const HMODULE m = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (m != nullptr) attr = reinterpret_cast<attr_fn>(reinterpret_cast<void *>(GetProcAddress(m, "DwmGetWindowAttribute")));
        }
        DWORD cloaked = 0;
        if (attr != nullptr && SUCCEEDED(attr(wnd, 14u /* DWMWA_CLOAKED */, &cloaked, sizeof cloaked)) && cloaked != 0u) w = 5;
    }
    if (why != nullptr) *why = w;
    return w == 0;
}
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource *resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

// The game's main window: the largest visible top-level window of its process.
struct GameWindowSearch { DWORD pid; HWND best; LONGLONG area; };
BOOL CALLBACK GameWindowProc(HWND w, LPARAM lp)
{
    GameWindowSearch *g = reinterpret_cast<GameWindowSearch *>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != g->pid || !IsWindowVisible(w) || GetWindow(w, GW_OWNER) != nullptr) return TRUE;
    RECT rc = {};
    if (!GetWindowRect(w, &rc)) return TRUE;
    const LONGLONG a = static_cast<LONGLONG>(rc.right - rc.left) * static_cast<LONGLONG>(rc.bottom - rc.top);
    if (a > g->area) { g->area = a; g->best = w; }
    return TRUE;
}
HWND FindGameWindow(DWORD pid)
{
    GameWindowSearch g = { pid, nullptr, 0 };
    EnumWindows(GameWindowProc, reinterpret_cast<LPARAM>(&g));
    return g.best;
}

// ---- the "MGPU Link" tab of this program's ReShade panel ----
// The add-on in the game owns these settings (and mgpu.ini). The tab shows them as the shared header has them and
// sends a change there; the add-on applies and writes it at the game's next frame. For half a second after a change
// the tab shows what was asked for, so a box does not jump back before the add-on has answered.
int g_shadow[MGPU_LINK_SET_KEYS] = {};
ULONGLONG g_shadow_until[MGPU_LINK_SET_KEYS] = {};
// What the frame loop knows, for the tab: the display's rate and how many frames reach it per frame of the game.
unsigned g_tab_refresh = 0, g_tab_mult = 0;
bool g_tab_auto_rest = false;   // automatic rests: the multiplier climbs (see AUTOMATIC AND A MULTIPLIER THAT CLIMBS)
void SendSetting(unsigned key, int value)
{
    mgpu_link_header *h = g_hdr;
    if (h == nullptr || key >= MGPU_LINK_SET_KEYS) return;
    const uint32_t i = h->set_put;
    h->set[i % MGPU_LINK_SETS].key = key;
    h->set[i % MGPU_LINK_SETS].value = value;
    MemoryBarrier();
    h->set_put = i + 1u;
    g_shadow[key] = value;
    g_shadow_until[key] = GetTickCount64() + 500u;
}
int Shown(unsigned key, int live) { return GetTickCount64() < g_shadow_until[key] ? g_shadow[key] : live; }

// ---- THE STATE, FOR THE PANEL (2026-12-08) ---------------------------------------------------------------------------
// Asked for in a report: the game's rate and the rate on the display, the limit and the multiplier, and for each card
// its load, temperature, power and memory in use; the processor's load. The two rates are counted by the loop. The
// cards' figures come from NVIDIA's own library (nvml.dll, part of the driver; what nvidia-smi shows), read by a thread
// of its own once a second and only while the panel is open - a call into it can take milliseconds, and the loop that
// shows the frames must not wait on it. Which card is which: this program's card by its place on the PCI bus (the
// adapter the add-on named, asked of Windows; the library says each card's bus); with two NVIDIA cards the other one
// renders the game. Cards of another make are not listed. The processor's temperature is not among them: Windows has
// no way to ask for it without a driver of one's own.
struct CardStat { char name[64]; int role; int util, temp, watt; unsigned long long used, total; };   // role: 1 output, 2 render, 0 not known
SRWLOCK g_stat_lock = SRWLOCK_INIT;
CardStat g_card[4];
int g_card_n = 0, g_cpu_pct = -1;
volatile LONG g_stat_state = 0;          // 0 not started, 1 starting, 2 running, 3 no nvml.dll or none of its cards, 4 the thread could not be made
volatile ULONGLONG g_stat_seen = 0;      // when the panel last drew the section (GetTickCount64)
double g_stat_fps_game = 0.0, g_stat_fps_out = 0.0;

DWORD WINAPI StatThread(void *)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    HMODULE nv = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (nv == nullptr)
    {
        wchar_t path[MAX_PATH] = {};
        if (ExpandEnvironmentStringsW(L"%ProgramW6432%\\NVIDIA Corporation\\NVSMI\\nvml.dll", path, MAX_PATH) != 0) nv = LoadLibraryW(path);
    }
    typedef int (*f_init)();
    typedef int (*f_count)(unsigned *);
    typedef int (*f_handle)(unsigned, void **);
    typedef int (*f_name)(void *, char *, unsigned);
    typedef int (*f_two)(void *, unsigned *);
    typedef int (*f_temp)(void *, int, unsigned *);
    typedef int (*f_mem)(void *, unsigned long long *);
    typedef int (*f_any)(void *, void *);
    const auto get = [&](const char *n) { return nv != nullptr ? GetProcAddress(nv, n) : nullptr; };
    const f_init init = reinterpret_cast<f_init>(get("nvmlInit_v2"));
    const f_count count = reinterpret_cast<f_count>(get("nvmlDeviceGetCount_v2"));
    const f_handle handle = reinterpret_cast<f_handle>(get("nvmlDeviceGetHandleByIndex_v2"));
    const f_name name = reinterpret_cast<f_name>(get("nvmlDeviceGetName"));
    const f_two util = reinterpret_cast<f_two>(get("nvmlDeviceGetUtilizationRates"));
    const f_temp temp = reinterpret_cast<f_temp>(get("nvmlDeviceGetTemperature"));
    const f_any tempv = reinterpret_cast<f_any>(get("nvmlDeviceGetTemperatureV"));
    const f_two power = reinterpret_cast<f_two>(get("nvmlDeviceGetPowerUsage"));
    const f_mem mem = reinterpret_cast<f_mem>(get("nvmlDeviceGetMemoryInfo"));
    f_any pci = reinterpret_cast<f_any>(get("nvmlDeviceGetPciInfo_v3"));
    if (pci == nullptr) pci = reinterpret_cast<f_any>(get("nvmlDeviceGetPciInfo_v2"));
    if (pci == nullptr) pci = reinterpret_cast<f_any>(get("nvmlDeviceGetPciInfo"));
    unsigned n = 0;
    if (init == nullptr || count == nullptr || handle == nullptr || init() != 0 || count(&n) != 0 || n == 0u)
    {
        Log("the state for the panel: NVIDIA's library (nvml.dll) %s - the cards' load is not shown",
            nv == nullptr ? "was not found" : "gave no card");
        InterlockedExchange(&g_stat_state, 3);
        return 0;
    }
    if (n > 4u) n = 4u;
    // this program's card: the bus the adapter the add-on named sits on (Windows, by the adapter's id)
    int own_bus = -1;
    {
        struct { LUID luid; UINT h; } ko = {};
        struct { UINT h; UINT type; void *data; UINT size; } kq = {};
        struct { UINT bus, device, function; } addr = {};
        struct { UINT h; } kc = {};
        typedef LONG (APIENTRY *f_kmt)(void *);
        HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        if (gdi == nullptr) gdi = LoadLibraryW(L"gdi32.dll");
        const f_kmt k_open = gdi ? reinterpret_cast<f_kmt>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid")) : nullptr;
        const f_kmt k_query = gdi ? reinterpret_cast<f_kmt>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo")) : nullptr;
        const f_kmt k_close = gdi ? reinterpret_cast<f_kmt>(GetProcAddress(gdi, "D3DKMTCloseAdapter")) : nullptr;
        const mgpu_link_header *h = g_hdr;
        if (k_open != nullptr && k_query != nullptr && k_close != nullptr && h != nullptr)
        {
            ko.luid.LowPart = h->adapter_luid_low; ko.luid.HighPart = static_cast<LONG>(h->adapter_luid_high);
            if (k_open(&ko) == 0)
            {
                kq.h = ko.h; kq.type = 6u /* KMTQAITYPE_ADAPTERADDRESS */; kq.data = &addr; kq.size = sizeof addr;
                if (k_query(&kq) == 0) own_bus = static_cast<int>(addr.bus);
                kc.h = ko.h;
                (void)k_close(&kc);
            }
        }
    }
    void *dev[4] = {};
    CardStat card[4] = {};
    int own = -1;
    for (unsigned i = 0; i < n; ++i)
    {
        if (handle(i, &dev[i]) != 0) dev[i] = nullptr;
        snprintf(card[i].name, sizeof card[i].name, "GPU %u", i);
        if (dev[i] != nullptr && name != nullptr)
        {
            char nm[96] = {};
            if (name(dev[i], nm, sizeof nm) == 0 && nm[0] != 0)
            {
                const char *sh = strncmp(nm, "NVIDIA ", 7) == 0 ? nm + 7 : nm;
                if (strncmp(sh, "GeForce ", 8) == 0) sh += 8;
                snprintf(card[i].name, sizeof card[i].name, "%s", sh);
            }
        }
        if (dev[i] != nullptr && pci != nullptr && own_bus >= 0)
        {
            unsigned char info[160] = {};
            unsigned bus = 0xFFFFFFFFu;
            if (pci(dev[i], info) == 0) memcpy(&bus, info + 20, 4);   // the bus number stands there in every version of the record
            if (bus == static_cast<unsigned>(own_bus)) own = static_cast<int>(i);
        }
    }
    for (unsigned i = 0; i < n; ++i)
        card[i].role = own < 0 ? 0 : (static_cast<int>(i) == own ? 1 : (n == 2u ? 2 : 0));
    Log("the state for the panel: %u NVIDIA card(s) read through nvml.dll; this program's card is %s (bus %d)",
        n, own >= 0 ? card[own].name : "not told apart", own_bus);
    InterlockedExchange(&g_stat_state, 2);
    FILETIME i0 = {}, k0 = {}, u0 = {};
    GetSystemTimes(&i0, &k0, &u0);
    const auto q = [](const FILETIME &f) { return (static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    for (;;)
    {
        if (GetTickCount64() - g_stat_seen > 3000u) { Sleep(300); GetSystemTimes(&i0, &k0, &u0); continue; }   // the panel is closed
        Sleep(1000);
        for (unsigned i = 0; i < n; ++i)
        {
            card[i].util = -1; card[i].temp = -1; card[i].watt = -1; card[i].used = 0; card[i].total = 0;
            if (dev[i] == nullptr) continue;
            unsigned two[2] = {};
            if (util != nullptr && util(dev[i], two) == 0) card[i].util = static_cast<int>(two[0]);
            unsigned t = 0;
            if (temp != nullptr && temp(dev[i], 0, &t) == 0) card[i].temp = static_cast<int>(t);
            else if (tempv != nullptr)
            {
                struct { unsigned version; int sensor; int temperature; } tv = { static_cast<unsigned>(12u | (1u << 24)), 0, 0 };
                if (tempv(dev[i], &tv) == 0) card[i].temp = tv.temperature;
            }
            unsigned mw[2] = {};
            if (power != nullptr && power(dev[i], mw) == 0) card[i].watt = static_cast<int>((mw[0] + 500u) / 1000u);
            unsigned long long m[6] = {};
            if (mem != nullptr && mem(dev[i], m) == 0) { card[i].total = m[0]; card[i].used = m[2]; }
        }
        FILETIME i1 = {}, k1 = {}, u1 = {};
        int cpu = -1;
        if (GetSystemTimes(&i1, &k1, &u1))
        {
            const unsigned long long idle = q(i1) - q(i0), all = (q(k1) - q(k0)) + (q(u1) - q(u0));   // kernel time holds the idle time
            if (all != 0ull && idle <= all) cpu = static_cast<int>(100.0 - 100.0 * static_cast<double>(idle) / static_cast<double>(all) + 0.5);
            i0 = i1; k0 = k1; u0 = u1;
        }
        AcquireSRWLockExclusive(&g_stat_lock);
        memcpy(g_card, card, sizeof g_card);
        g_card_n = static_cast<int>(n);
        g_cpu_pct = cpu;
        ReleaseSRWLockExclusive(&g_stat_lock);
    }
}

void DrawState(mgpu_link_header *h)
{
    ImGui::SeparatorText("상태");
    g_stat_seen = GetTickCount64();
    if (InterlockedCompareExchange(&g_stat_state, 1, 0) == 0)
    {
        const HANDLE t = CreateThread(nullptr, 0, StatThread, nullptr, 0, nullptr);
        if (t != nullptr) CloseHandle(t); else InterlockedExchange(&g_stat_state, 4);
    }
    if (g_stat_fps_game > 0.5)
        ImGui::Text("게임(베이스) %.1f fps  ->  화면 %.0f fps  (x%.2f)", g_stat_fps_game, g_stat_fps_out, g_stat_fps_out / g_stat_fps_game);
    else ImGui::TextDisabled("게임(베이스) - fps  ->  화면 - fps");
    {
        const unsigned now = h->lock_now_fps100;
        char lim[64];
        if (h->lock_mode == 0u || now == 0u || now >= 48000u) snprintf(lim, sizeof lim, "제한 없음");
        else snprintf(lim, sizeof lim, "%s %.2f fps", h->lock_mode == 2u ? "자동" : "고정", now / 100.0);
        if (g_tab_mult != 0u) ImGui::Text("게임 프레임 제한: %s  |  배수 x%u  |  디스플레이 %u Hz", lim, g_tab_mult, g_tab_refresh);
        else ImGui::Text("게임 프레임 제한: %s  |  디스플레이 %u Hz", lim, g_tab_refresh);
    }
    CardStat card[4];
    int n = 0, cpu = -1;
    AcquireSRWLockShared(&g_stat_lock);
    memcpy(card, g_card, sizeof card);
    n = g_card_n; cpu = g_cpu_pct;
    ReleaseSRWLockShared(&g_stat_lock);
    const LONG st = g_stat_state;
    if (st == 3) ImGui::TextDisabled("그래픽 카드 상태를 읽을 수 없습니다 (NVIDIA 카드 전용).");
    else if (st == 4) ImGui::TextDisabled("그래픽 카드 상태를 읽을 수 없습니다.");
    else if (n == 0) ImGui::TextDisabled("그래픽 카드 상태를 읽는 중...");
    for (int pass = 0; pass < 3; ++pass)   // the render card first, then this program's, then any other
        for (int i = 0; i < n; ++i)
        {
            const CardStat &c = card[i];
            if (c.role != (pass == 0 ? 2 : pass == 1 ? 1 : 0)) continue;
            char u[16] = "-", t[16] = "-", w[16] = "-", v[40] = "-";
            if (c.util >= 0) snprintf(u, sizeof u, "%d%%", c.util);
            if (c.temp >= 0) snprintf(t, sizeof t, "%d°C", c.temp);
            if (c.watt >= 0) snprintf(w, sizeof w, "%d W", c.watt);
            if (c.total != 0ull) snprintf(v, sizeof v, "%.1f / %.1f GB", c.used / 1073741824.0, c.total / 1073741824.0);
            ImGui::Text("%s (%s): 사용률 %s  |  온도 %s  |  전력 %s  |  VRAM %s",
                        c.role == 2 ? "렌더 카드" : c.role == 1 ? "출력 카드" : "그래픽 카드", c.name, u, t, w, v);
        }
    if (cpu >= 0) ImGui::Text("CPU 사용률 %d%%", cpu);
    ImGui::TextDisabled("1초마다 갱신됩니다.");
}
void DrawLinkTab(reshade::api::effect_runtime *)
{
    mgpu_link_header *h = g_hdr;
    if (h == nullptr) { ImGui::TextUnformatted("아직 게임과 연결되지 않았습니다."); return; }
    ImGui::TextDisabled("Home 키로 열고 닫습니다. 프레임 생성 설정은 옆 탭에 있습니다.");

    DrawState(h);

    ImGui::SeparatorText("게임 프레임 제한");
    ImGui::TextDisabled("게임이 그리는 프레임(베이스 프레임)의 제한입니다.");
    {
        const int mode = Shown(MGPU_LINK_SET_LOCK_MODE, static_cast<int>(h->lock_mode));
        if (ImGui::RadioButton("자동 (주사율 ÷ 프레임 생성 배수)", mode == 2)) SendSetting(MGPU_LINK_SET_LOCK_MODE, 2);
        if (ImGui::RadioButton("고정", mode == 1)) SendSetting(MGPU_LINK_SET_LOCK_MODE, 1);
        ImGui::SameLine();
        if (ImGui::RadioButton("제한 없음", mode == 0)) SendSetting(MGPU_LINK_SET_LOCK_MODE, 0);
        if (mode == 1)
        {
            // whole frames a second only (2026-12-05): a value with a fraction from before shows rounded and stays until moved
            static bool fps_drag = false;
            static int fps = 38;
            if (!fps_drag) fps = (Shown(MGPU_LINK_SET_LOCK_FPS, static_cast<int>(h->lock_fps100)) + 50) / 100;
            ImGui::SliderInt("게임 fps", &fps, 20, 240);
            fps_drag = ImGui::IsItemActive();
            if (ImGui::IsItemDeactivatedAfterEdit()) SendSetting(MGPU_LINK_SET_LOCK_FPS, (fps < 20 ? 20 : (fps > 240 ? 240 : fps)) * 100);
        }
        const unsigned now = h->lock_now_fps100;
        if (g_tab_auto_rest)
            ImGui::TextWrapped("현재: 다이내믹 배수라 자동 제한을 쉬는 중입니다. (x%u, 디스플레이 %u Hz)",
                               g_tab_mult, g_tab_refresh);
        else if (now != 0u && g_tab_mult != 0u)
            ImGui::Text("현재: 게임 %.2f fps, x%u = %.1f fps (디스플레이 %u Hz)", now / 100.0, g_tab_mult,
                        now / 100.0 * g_tab_mult, g_tab_refresh);
        else if (now != 0u) ImGui::Text("현재: 게임 %.2f fps", now / 100.0);
        else ImGui::TextUnformatted("현재: 게임 프레임 제한 없음");
        ImGui::TextDisabled("자동은 프레임 생성의 배수를 따릅니다.");
        bool vs = g_vsync;
        if (ImGui::Checkbox("수직동기화 (테어링 없음)", &vs)) { g_vsync = vs; CamSave(g_cam_enable); }
        ImGui::TextDisabled("프레임 생성과 같이 쓰면 지연이 늘 수 있습니다.");
    }

    if (g_ngx_copies > 1u)   // see THE NGX CORE ALREADY HERE FIRST
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "NVIDIA NGX가 %u벌 올라와 있습니다. 프레임 생성이 안 되면 드라이버를 클린 설치해 보세요.", g_ngx_copies);

    ImGui::SeparatorText("SDR 게임을 HDR로 출력");
    {   // SDR GAME, HDR OUT (2026-12-08)
        bool sh = g_sdrhdr_want;
        if (ImGui::Checkbox("SDR 게임을 HDR로 출력 (다음 실행부터 적용)", &sh)) { g_sdrhdr_want = sh; CamSave(g_cam_enable); }
        if (g_sdrhdr_state == 1) ImGui::TextDisabled("사용 중. Windows 자동 HDR은 꺼 두세요.");
        else if (g_sdrhdr_state == 2) ImGui::TextDisabled("이미 HDR로 나오는 게임입니다.");
        else if (g_sdrhdr_state == 3) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Windows에서 HDR을 켜고 게임을 다시 실행하세요.");
        else if (g_sdrhdr_state == 4) ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "준비하지 못했습니다. mgpu_host.log를 확인하세요.");
        else if (g_sdrhdr_want) ImGui::TextDisabled("다음 실행부터 적용됩니다.");
        else ImGui::TextDisabled("HDR이 없는 게임을 HDR로 바꿔 내보냅니다.");
        if (g_sdrhdr_want || g_sdrhdr_state == 1)
        {
            int lv = g_sdrhdr_level;
            ImGui::SliderInt("HDR 강도", &lv, 0, 100);
            if (lv != g_sdrhdr_level) g_sdrhdr_level = lv;
            if (ImGui::IsItemDeactivatedAfterEdit()) CamSave(g_cam_enable);
            float lw = 0.0f, lp = 0.0f;
            SdrHdrLevels(&lw, &lp);
            ImGui::TextDisabled("0은 SDR 그대로. 올릴수록 밝은 곳은 더 밝게, 그림자는 더 어둡게, 색은 진하게.");
            ImGui::TextDisabled("전체 밝기는 Windows의 'SDR 콘텐츠 밝기'를 따릅니다.");
            ImGui::TextDisabled("지금: 화면 %d nits%s, 최대 %d nits (디스플레이 %u nits)",
                                static_cast<int>(lw + 0.5f), g_sdrhdr_win_white > 0 ? "" : " (기본값)",
                                static_cast<int>(lp + 0.5f), g_sdrhdr_display_peak);
            ImGui::TextDisabled("켜면 HUD 잔상 줄이기는 동작하지 않습니다.");
            if (g_sdrhdr_tune_show)
            {   // a test (HostTestWindow): the three amounts the one slider stands for, to be matched by eye and then fixed in the code
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "[시험용] 저장되지 않습니다.");
                ImGui::SliderInt("전체 밝기 올림 (%)", &g_sdrhdr_tune_lift, 0, 50);
                ImGui::SliderInt("중간 밝기 올림", &g_sdrhdr_tune_mid, 0, 100);
                ImGui::SliderInt("색 진하기 (%)", &g_sdrhdr_tune_sat, 80, 150);
                ImGui::SliderInt("어두운 부분 누름 (%)", &g_sdrhdr_tune_dark, 0, 60);
                ImGui::TextDisabled("HDR 강도에 비례합니다.");
            }
        }
    }

    ImGui::SeparatorText("프레임 생성 입력");
    {
        bool cam = g_cam_enable;
        if (ImGui::Checkbox("게임의 실제 카메라 정보 사용 (추정값 대신)", &cam)) { g_cam_enable = cam; CamSave(cam); }
        const LONG st = g_cam_state;
        if (st == 2)
            ImGui::Text("%s 게임 카메라로 처리한 프레임 %llu, 그렇지 않은 프레임 %llu", g_cam_enable ? "사용 중." : "꺼짐: 추정 카메라 사용.",
                        g_cam_frames_game, g_cam_frames_none + g_cam_frames_gap);
        else if (st == 1) ImGui::TextDisabled("대기 중: MFG Unlock 탭에서 프레임 생성을 켜세요.");
        else if (st == 0) ImGui::TextDisabled("게임을 다시 시작하면 적용됩니다.");
        else ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "설정하지 못했습니다 (단계 %d). 추정 카메라를 사용합니다.", static_cast<int>(-st));
        ImGui::TextDisabled("시야각과 카메라 움직임을 프레임 생성에 넘깁니다.");
        bool mf = g_menu_fg;
        if (ImGui::Checkbox("메뉴, 로딩 화면에서도 프레임 생성", &mf)) { g_menu_fg = mf; CamSave(g_cam_enable); }
        ImGui::TextDisabled("메뉴 화면이 이상하면 끄세요. 이런 화면에는 DLSS 5를 적용하지 않습니다.");
        bool hl = g_hl_enable;
        if (ImGui::Checkbox("HUD 없는 화면도 프레임 생성에 넘기기 (HUD 잔상 줄이기)", &hl))
        {
            g_hl_enable = hl; CamSave(g_cam_enable);
            SendSetting(MGPU_LINK_SET_HUDLESS, hl ? 1 : 0);
        }
        if (g_hl_state == 0)
            ImGui::TextDisabled(g_hl_enable ? "이 게임에서는 HUD를 찾지 못했습니다 (방금 켰다면 다음 실행부터)." : "꺼짐.");
        else if (!g_hl_enable) ImGui::TextDisabled("꺼짐 (전송은 다음 실행부터 멈춥니다).");
        else if (g_hl_state == 1) ImGui::TextDisabled("기다리는 중입니다.");
        else if (g_hl_state == 2) ImGui::TextDisabled("사용 중. HUD %.1f%%, 넘긴 프레임 %llu", g_hl_share * 100.0, g_hl_used_n);
        else if (g_hl_state == 4) ImGui::TextDisabled("사용 중 (HUD 레이어). HUD %.1f%%, 넘긴 프레임 %llu", g_hl_share * 100.0, g_hl_used_n);
        else if (g_hl_state == 5)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "쓰지 않음: 레이어가 화면의 %.0f%%를 덮습니다 (메뉴면 정상).", g_hl_share * 100.0);
        else ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "쓰지 않음: 화면과 %.0f%%가 다릅니다 (메뉴면 정상).", g_hl_share * 100.0);
        ImGui::TextDisabled("DLSS 5는 HUD를 뺀 화면에 적용됩니다.");
        {   // see HUD EDGES
            int e = g_hud_edge;
            ImGui::SetNextItemWidth(220.0f);
            if (ImGui::SliderInt("HUD 경계 여유 (픽셀)", &e, 0, 50)) { g_hud_edge = e; CamSave(g_cam_enable); }
            ImGui::TextDisabled("HUD 테두리 잔상이 남으면 올려 보세요. 0은 끔. 너무 넓히면 HUD 주변 배경이 끊겨 보입니다.");
            ImGui::TextDisabled("HUD 없는 화면을 쓰는 게임(붉은사막 등)에만 적용됩니다. 4픽셀 단위로 적용됩니다.");
        }
        // THE HUD REGION IN TILES: no switch of its own any more (2026-12-09), one line while it is followed
        if (g_hl_tiles && g_tile_state == 2)
            ImGui::TextDisabled("HUD가 있는 부분만 받는 중: %u / %u칸, %.1f MB (전체 %.1f MB)", g_tile_act, g_tile_total,
                                g_tile_bytes / 1048576.0, g_tile_whole / 1048576.0);
        {   // A GAME THAT IS NOT ON THE LIST (2026-12-09: one switch for the two ways). THE UI LAYER, FOUND BY ITSELF is the
            // add-on's (from the next start); THE HUD, FOUND BY WHAT STAYS ON THE SCREEN is this program's (at once) and
            // stands back while the game's own HUD-less frame or layer is in use.
            bool hf = g_hud_find || g_ui_auto;
            if (ImGui::Checkbox("[실험적 기능] 지원 목록에 없는 게임에서 HUD 찾기", &hf))
            {
                g_hud_find = hf;
                g_ui_auto = hf;
                SendSetting(MGPU_LINK_SET_UI_AUTO, hf ? 1 : 0);
                CamSave(g_cam_enable);
            }
            if (!hf) ImGui::TextDisabled("꺼짐. HUD 레이어를 찾아보고(다음 실행부터), 없으면 화면에 그대로 있는 부분을 HUD로 봅니다.");
            else if (g_find_state == 2) ImGui::TextDisabled("사용 중 (화면 분석). 찾은 HUD %.1f%%, 넘긴 프레임 %llu", g_find_share * 100.0, g_find_used_n);
            else if (g_find_state == 3) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "쓰지 않음: 찾은 부분이 화면의 %.0f%%입니다.", g_find_share * 100.0);
            else if (g_find_state == 4) ImGui::TextDisabled("게임에서 HUD를 받고 있어 화면 분석은 쉽니다.");
            else if (g_find_state == 5) ImGui::TextDisabled("이 화면 형식에서는 화면 분석을 쓸 수 없습니다.");
            else if (g_find_state == 6) ImGui::TextDisabled("DLSS 5를 이 카드에서 실행하는 동안에는 화면 분석을 쓰지 않습니다.");
            else if (g_find_state == 1) ImGui::TextDisabled("찾는 중: 카메라를 움직이면 찾기 시작합니다. (살펴본 프레임 %llu)", g_find_judged_n);
            else ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "화면 분석을 준비하지 못했습니다. mgpu_host.log를 확인하세요.");
            ImGui::TextDisabled("붉은사막, 사이버펑크 2077에는 필요 없습니다. HUD가 깜빡이거나 화면이 이상하면 끄세요.");
        }
        bool nr = g_nr;
        if (ImGui::Checkbox("게임 전용 RenoDX 애드온의 DLSS 5를 이 카드에서 실행", &nr)) { g_nr = nr; CamSave(g_cam_enable); }
        if (g_nr_state < 0) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "이 화면 형식에서는 쓸 수 없습니다 (mgpu_host.log 참고).");
        else
        {
            ImGui::TextDisabled("Hook Point 세 가지(Before Upscaler, After Upscaler, After Tone Map)를 지원합니다.");
            ImGui::TextDisabled("RenoDX DLSS 애드온을 쓸 때는 꺼 두세요.");
            if (g_nr)
            {
                bool tm = g_tm;
                if (ImGui::Checkbox("완성된 HDR 화면도 넘겨주기 (Hook Point: After Tone Map용)", &tm)) { g_tm = tm; CamSave(g_cam_enable); }
                if (g_tm_state == 2) ImGui::TextDisabled("After Tone Map: 준비됨");
                else if (g_tm_state == 1)
                    ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "After Tone Map: 준비 중, 처음 한 번만 (약 1분, %u백만 번 시도)", g_tm_tried_m);
                else if (g_tm_state == 3) ImGui::TextDisabled("After Tone Map: HDR에서만 됩니다.");
                else if (g_tm_state == 0) ImGui::TextDisabled("After Tone Map: 켜면 준비합니다 (약 1분).");
                else ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "After Tone Map: 쓸 수 없습니다 (mgpu_host.log 참고).");
                static bool white_drag = false;
                static int white = 200;
                if (!white_drag) white = g_nr_white;
                ImGui::SliderInt("화면 흰색 밝기 (nit, HDR)", &white, 80, 400);
                white_drag = ImGui::IsItemActive();
                if (white >= 40 && white <= 1000) g_nr_white = white;
                if (ImGui::IsItemDeactivatedAfterEdit()) CamSave(g_cam_enable);
                ImGui::TextDisabled("게임 HDR 설정의 흰색 밝기에 맞추세요. After Tone Map에서는 쓰이지 않습니다.");
            }
        }
    }

    if (h->own_dlss5 != 0)   // only with OwnDlss5=1 typed into mgpu.ini
        ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "mgpu.ini에 OwnDlss5=1: 게임 쪽 애드온도 DLSS 5를 실행합니다.");

    ImGui::SeparatorText("화면 표시 (OSD)");
    const unsigned f = h->osd_flags;
    bool b = Shown(MGPU_LINK_SET_OSD_FPS, (f & MGPU_LINK_OSD_FPS) ? 1 : 0) != 0;
    if (ImGui::Checkbox("화면 FPS (초당 표시 프레임)", &b)) SendSetting(MGPU_LINK_SET_OSD_FPS, b ? 1 : 0);
    b = Shown(MGPU_LINK_SET_OSD_FRAMETIME, (f & MGPU_LINK_OSD_FRAMETIME) ? 1 : 0) != 0;
    if (ImGui::Checkbox("프레임 시간", &b)) SendSetting(MGPU_LINK_SET_OSD_FRAMETIME, b ? 1 : 0);
    b = Shown(MGPU_LINK_SET_OSD_GAMEFPS, (f & MGPU_LINK_OSD_GAMEFPS) ? 1 : 0) != 0;
    if (ImGui::Checkbox("게임 FPS (게임이 그리는 프레임)", &b)) SendSetting(MGPU_LINK_SET_OSD_GAMEFPS, b ? 1 : 0);
    b = Shown(MGPU_LINK_SET_OSD_LATENCY, (f & MGPU_LINK_OSD_LATENCY) ? 1 : 0) != 0;
    if (ImGui::Checkbox("지연 시간: 렌더 지연 (화면까지의 PC 지연)", &b)) SendSetting(MGPU_LINK_SET_OSD_LATENCY, b ? 1 : 0);
    const int corner = Shown(MGPU_LINK_SET_OSD_CORNER, static_cast<int>(h->osd_corner));
    static const char *const kCorner[4] = { "왼쪽 위", "오른쪽 위", "왼쪽 아래", "오른쪽 아래" };
    for (int i = 0; i < 4; ++i)
    {
        if (i != 0) ImGui::SameLine();
        if (ImGui::RadioButton(kCorner[i], corner == i)) SendSetting(MGPU_LINK_SET_OSD_CORNER, i);
    }
    static bool dragging = false;
    static float size = 2.0f;
    if (!dragging) size = static_cast<float>(Shown(MGPU_LINK_SET_OSD_SCALE, static_cast<int>(h->osd_scale10))) / 10.0f;
    ImGui::SliderFloat("크기", &size, 0.3f, 6.0f, "x%.1f");
    dragging = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit()) SendSetting(MGPU_LINK_SET_OSD_SCALE, static_cast<int>(size * 10.0f + 0.5f));

    ImGui::SeparatorText("마우스");
    {   // the pointer put back (2026-12-06): the add-on's PtrRestore, moved from here
        bool pr = g_ptr_restore;
        if (ImGui::Checkbox("마우스가 왼쪽 위 구석으로 튀면 원래 자리로 되돌리기", &pr))
        {
            g_ptr_restore = pr;
            SendSetting(MGPU_LINK_SET_PTR_RESTORE, pr ? 1 : 0);
        }
        ImGui::TextDisabled("직접 움직인 것은 건드리지 않습니다.");
    }
}

long long Qpc()
{
    LARGE_INTEGER q = {};
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}

// The last thing this program did to its window, and when: the mouse pointer's log lines name it (2026-12-01, a
// pointer that shows up in play: which of these, if any, comes just before it).
const char *g_evt = "the start";
long long g_evt_qpc = 0;
void Mark(const char *what) { g_evt = what; g_evt_qpc = Qpc(); }

// Mean and largest of a run of durations, in milliseconds.
struct Stat
{
    double sum = 0.0, max = 0.0;
    unsigned n = 0;
    void add(double ms) { sum += ms; if (ms > max) max = ms; ++n; }
    double mean() const { return n ? sum / n : 0.0; }
    void clear() { sum = 0.0; max = 0.0; n = 0; }
};

// The on-screen display: the figures the add-on used to draw on its own picture (frames shown per second, latency),
// now drawn here, on the picture that is shown. Text is rendered with GDI into a small bitmap (its coverage, one
// byte a pixel). A compute pass then lays it over the frame the way the add-on's display looked: the picture
// darkened behind it (a 45 percent black panel), the text on top - and the result is copied onto the back buffer.
// Where that pass cannot be set up (a BGRA swap chain, a failure) the display is an opaque box instead.
// Never fatal: anything that fails leaves the display off.
// ---- A GAME ADD-ON'S DLSS 5 THROUGH THE STAND-IN CALL (2026-12-05) ----
// "RenoDX - Crimson Desert" (the game's own RenoDX add-on, with DLSS 5 built in) was put on this side in place of
// RenoDX DLSS. It is made for the game's process and finds its place in the frame there. Read from its log here:
//   After Tone Map: "frame generation seen; a present-time pass runs after the final pass instead" - the final pass is
//     a draw of the game's, which this program does not have; nothing ran in four minutes.
//   Before Upscaler: "no barrier call has handed the colour input and the output to the upscaler together for 120
//     frames" - it waits for ONE ResourceBarrier call that names the upscaler's colour input and its output, and runs
//     its model on the colour input there, in place.
// A trial the same evening gave it that call with the frame, scaled to the stand-in's size, as the colour input, and
// showed the result small in a corner: the add-on ran ("running at the scene before the upscaler, at render
// resolution ... picture 2560x1440 format 24 scene-linear (edited in place)", two passes of 4.2 ms each), DLSS 5 was
// on the picture - and the colours were wrong, because it takes what it is handed for the game's scene before tone
// mapping: linear light, and here it got the finished HDR10 signal.
// So, per frame, while the panel's switch is on:
//   1 in:  the frame (HDR10: ST.2084, BT.2020; or SDR) -> linear light in BT.709, the picture's white at 1, scaled to
//          the stand-in's size (the depth's and the vectors', so they fit it); written twice, to `pic` and to `base`.
//   2      one barrier call with `pic` and the stand-in's output, then the stand-in: the add-on edits `pic`.
//   3 out: the frame at its own size again, changed by what the add-on changed: per colour channel
//          (frame + e) * (pic + e) / (base + e) - e, in linear light; where the add-on changed nothing that is the
//          frame itself, and the frame's own detail above the stand-in's size stays. Back to the frame's signal, into
//          `fin`, which goes to the back buffer in place of the frame.
// With no add-on answering, `pic` equals `base` and the frame comes out as it went in. The switch and the picture's
// white (nits, for HDR10) are in the panel (Frame generation inputs), kept in mgpu.ini.
bool g_nr = false;               // the panel's switch
bool g_menu_fg = true;           // the panel's switch (HostMenuFg): see A MENU: FRAMES WITHOUT THE GAME'S VECTORS
bool g_hl_enable = true;         // the panel's switch (HostHudLess): see THE HUD-LESS FRAME
bool g_ui_shadow = true;         // the UI layer takes in the 2 pixels around the HUD (its drop shadow); HostUiExact=1 in the file: not
bool g_ui_auto = false;          // the panel's switch (LinkUiAuto, the add-on's key): THE UI LAYER, FOUND BY ITSELF (experimental)
// THE HUD REGION IN TILES (2026-12-07; host_link_proto.h says what it is): on with the HUD switch since 2026-12-09
// (HostHudWhole=1 in the file turns it off); before that the panel's switch (HostHudTiles, off unless
// switched on: experimental), and for the panel: tiles that hold HUD / all tiles, the bytes the add-on's newest frame
// carried, and 0 off, 1 waiting for a measurement, 2 followed by the add-on, 3 this frame size has too many tiles.
bool g_hl_tiles = true;
// THE HUD, FOUND BY WHAT STAYS ON THE SCREEN (2026-12-09; see struct HudFind): the panel's switch (HostHudFind, off
// unless switched on: experimental, at once), the test key, and for the panel: 0 not set up, 1 looking, 2 in use,
// 3 not used (too much of the picture), 4 the game's own HUD-less frame or HUD layer is in use instead, 5 not for this
// picture format, 6 not while the relay's DLSS 5 makes the frame.
bool g_hud_find = false;
int g_hud_find_show = 0;
int g_find_state = 0;
double g_find_share = -1.0;
unsigned long long g_find_used_n = 0, g_find_judged_n = 0;
// SDR GAME, HDR OUT (2026-12-08): the panel's switch (HostSdrHdr, from the next start), its one slider (at once:
// HostSdrHdrLevel 0..100, as Game Bar's intensity; the bright end's limit is what the display says its peak is,
// 1000 at most, 600 if it says none), the state for
// the panel (0 off, 1 in use, 2 the game's picture is HDR already, 3 the display is not in HDR, 4 it could not be set
// up) and the display's own peak in nits.
bool g_sdrhdr_want = false;
int g_sdrhdr_level = 50, g_sdrhdr_peak = 0, g_sdrhdr_state = 0;
unsigned g_sdrhdr_display_peak = 0;
// The picture's white is NOT the slider's (2026-12-08, the user: the whole picture went brighter and darker with it,
// which is not what an HDR strength does): it is what Windows shows SDR at on this display in HDR (Settings, "SDR
// content brightness"), read once at the start and then every two seconds by a thread of its own, 200 nits if it
// cannot be read. The slider is only the bright end: from that same white (0: no raise, the SDR picture as it is)
// to the display's limit (100).
wchar_t g_sdrhdr_gdi[32] = {};            // the display's GDI name (\\.\DISPLAY1), from DXGI
volatile LONG g_sdrhdr_win_white = 0;     // nits, 0 = not read
int ReadSdrWhite()
{
    struct white_info { DISPLAYCONFIG_DEVICE_INFO_HEADER header; ULONG level; };   // DISPLAYCONFIG_SDR_WHITE_LEVEL (type 11)
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS || np == 0u) return 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm != 0u ? nm : 1u);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return 0;
    for (UINT32 i = 0; i < np; ++i)
    {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (g_sdrhdr_gdi[0] != 0 && lstrcmpiW(src.viewGdiDeviceName, g_sdrhdr_gdi) != 0) continue;
        white_info w = {};
        w.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(11);
        w.header.size = sizeof(w);
        w.header.adapterId = paths[i].targetInfo.adapterId;
        w.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&w.header) != ERROR_SUCCESS) continue;
        const unsigned long long nits = static_cast<unsigned long long>(w.level) * 80ull / 1000ull;
        return nits >= 40ull && nits <= 1000ull ? static_cast<int>(nits) : 0;
    }
    return 0;
}
DWORD WINAPI SdrWhiteThread(void *)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    // Every 2 s while the panel is open (the user may be moving Windows' slider and looking at the result), every 30 s
    // otherwise (2026-12-09: asking Windows for its display set-up every 2 s for a whole session is more than is needed).
    ULONGLONG last = GetTickCount64();
    for (;;)
    {
        Sleep(2000);
        const ULONGLONG now = GetTickCount64();
        const bool panel = now - static_cast<ULONGLONG>(g_stat_seen) < 3000ull;
        if (!panel && now - last < 30000ull) continue;
        last = now;
        const int n = ReadSdrWhite();
        if (n > 0) InterlockedExchange(&g_sdrhdr_win_white, n);
    }
}
// What the one slider stands for besides the bright end (2026-12-08, the user: Game Bar's slider made the whole picture
// a little brighter too): the whole picture raised by `lift` per cent at 100, how far down the raise reaches (`mid`
// 0..100 -> the curve's power 3.0..0.5; 60 = 1.5) and the colours' strength at 100 (`sat` per cent). With
// HostTestWindow set the panel shows the three as sliders, to be matched by eye against Game Bar; not kept in the file.
bool g_sdrhdr_tune_show = false;
int g_sdrhdr_tune_dark = 25;   // the dark part (under a level of 0.18, the middle grey) pressed down by up to this many per cent at 100: the user, "a rock's shadow may well go darker"
int g_sdrhdr_tune_lift = 10, g_sdrhdr_tune_mid = 60, g_sdrhdr_tune_sat = 115;   // 115: a guess (the user: Game Bar's slider moved the colours too), to be replaced by what is matched by eye
void SdrHdrTune(float *expo, float *sat, float *dark)
{
    const float t = static_cast<float>(g_sdrhdr_level < 0 ? 0 : (g_sdrhdr_level > 100 ? 100 : g_sdrhdr_level)) * 0.01f;
    const int m = g_sdrhdr_tune_mid < 0 ? 0 : (g_sdrhdr_tune_mid > 100 ? 100 : g_sdrhdr_tune_mid);
    *expo = 3.0f - 2.5f * static_cast<float>(m) * 0.01f;
    *sat = 1.0f + (static_cast<float>(g_sdrhdr_tune_sat) * 0.01f - 1.0f) * t;
    const int d = g_sdrhdr_tune_dark < 0 ? 0 : (g_sdrhdr_tune_dark > 60 ? 60 : g_sdrhdr_tune_dark);
    *dark = static_cast<float>(d) * 0.01f * t;
}
void SdrHdrLevels(float *white, float *peak)
{
    const float limit = static_cast<float>(g_sdrhdr_peak != 0 ? g_sdrhdr_peak
        : (g_sdrhdr_display_peak >= 300u ? static_cast<int>(g_sdrhdr_display_peak > 1000u ? 1000u : g_sdrhdr_display_peak) : 600));
    const float t = static_cast<float>(g_sdrhdr_level < 0 ? 0 : (g_sdrhdr_level > 100 ? 100 : g_sdrhdr_level)) * 0.01f;
    const LONG win = g_sdrhdr_win_white;
    const float w = (win > 0 ? static_cast<float>(win) : 200.0f) * (1.0f + static_cast<float>(g_sdrhdr_tune_lift) * 0.01f * t);
    *white = w;
    *peak = limit > w ? w + (limit - w) * t : w;
}
unsigned g_tile_act = 0, g_tile_total = 0, g_tile_bytes = 0, g_tile_state = 0, g_tile_whole = 0;
static_assert(MGPU_LINK_TILE_PX == 128u, "the HUD-less shader takes a tile as 128 pixels (>> 7)");
bool g_ptr_restore = true;       // the panel's switch (PtrRestore, the add-on's key): a pointer that jumps to the top left corner is put back
// The game in a menu, fps. Held low, keys act as if held there and the save list fills slowly; not held at all, the game
// takes the cards and frames hardly get across (2026-12-06, Cyberpunk 2077). It had a slider (HostMenuFps); taken out on
// 2026-12-25, asked for: moving it changed nothing to be seen. The key in older files is not read any more.
int g_menu_hold = 180;
bool g_menu_hold_dirty = true;   // to be told to the add-on (once at the start, and when moved)
int g_hl_state = 0;              // 0 none this session, 1 waiting for one, 2 used, 3 not used: too much of it differs from the frame
double g_hl_share = -1.0;        // the share of the frame's pixels that differ from it, last measured (-1 = not yet)
unsigned long long g_hl_used_n = 0, g_hl_refused_n = 0, g_hl_tagged = 0;
int g_nr_state = 0;              // 0 not set up, 1 ready, -1 could not be set up
int g_nr_white = 200;            // the picture's white in nits (HDR10 only)
const char kNrCommon[] = R"(
cbuffer params : register(b0) { uint sw; uint sh; uint dw; uint dh; uint hdr; float white; uint tm; float pad1; };
float3 decode(float3 v)
{
    if (hdr == 0u) return pow(max(v, 0.0), 2.2);
    float3 p = pow(max(v, 0.0), 1.0 / 78.84375);
    float3 n = max(p - 0.8359375, 0.0);
    float3 d = 18.8515625 - 18.6875 * p;
    float3 y = pow(n / d, 1.0 / 0.1593017578125) * (10000.0 / white);
    return float3(dot(y, float3(1.6605, -0.5876, -0.0728)), dot(y, float3(-0.1246, 1.1329, -0.0083)), dot(y, float3(-0.0182, -0.1006, 1.1187)));
}
float3 encode(float3 c)
{
    if (hdr == 0u) return pow(max(c, 0.0), 1.0 / 2.2);
    float3 y = float3(dot(c, float3(0.6274, 0.3293, 0.0433)), dot(c, float3(0.0691, 0.9195, 0.0114)), dot(c, float3(0.0164, 0.0880, 0.8956)));
    float3 p = pow(max(y, 0.0) * (white / 10000.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
}
)";
const char kNrIn[] = R"(
Texture2D<float4> gSrc : register(t0);
RWTexture2D<float4> gPic : register(u0);
RWTexture2D<float4> gBase : register(u1);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= dw || id.y >= dh) return;
    float2 p = (float2(id.xy) + 0.5) * float2(float(sw), float(sh)) / float2(float(dw), float(dh)) - 0.5;
    float2 fl = floor(p);
    float2 f = p - fl;
    int2 i = int2(fl);
    int2 hi = int2(int(sw) - 1, int(sh) - 1);
    float3 a = decode(gSrc.Load(int3(clamp(i, int2(0, 0), hi), 0)).rgb);
    float3 b = decode(gSrc.Load(int3(clamp(i + int2(1, 0), int2(0, 0), hi), 0)).rgb);
    float3 c = decode(gSrc.Load(int3(clamp(i + int2(0, 1), int2(0, 0), hi), 0)).rgb);
    float3 d = decode(gSrc.Load(int3(clamp(i + int2(1, 1), int2(0, 0), hi), 0)).rgb);
    float3 v = max(lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y), 0.0);
    gPic[id.xy] = float4(v, 1.0);
    gBase[id.xy] = float4(v, 1.0);
}
)";
// AT THE FRAME'S SIZE (2026-12-05, later): step 3 in three parts, so that the add-on's two other places get the
// picture at the frame's own size, as they do in the game (see AFTER TONE MAP below for how they are reached).
// up: the frame in linear light with the change of the pass before the upscaler (what step 3 was), twice: into `lin`
//     and into the stand-in's output, which is the frame's size for this and is "the scene after the upscaler" to the
//     add-on. It runs its pass on that one when it leaves UNORDERED_ACCESS, if After Upscaler is its place.
const char kNrUp[] = R"(
Texture2D<float4> gSrc : register(t0);
Texture2D<float4> gPic : register(t1);
Texture2D<float4> gBase : register(t2);
RWTexture2D<float4> gLin : register(u0);
RWTexture2D<float4> gAfter : register(u1);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= sw || id.y >= sh) return;
    float3 x = decode(gSrc.Load(int3(id.xy, 0)).rgb);
    float2 p = (float2(id.xy) + 0.5) * float2(float(dw), float(dh)) / float2(float(sw), float(sh)) - 0.5;
    float2 fl = floor(p);
    float2 f = p - fl;
    int2 i = int2(fl);
    int2 hi = int2(int(dw) - 1, int(dh) - 1);
    int3 q0 = int3(clamp(i, int2(0, 0), hi), 0);
    int3 q1 = int3(clamp(i + int2(1, 0), int2(0, 0), hi), 0);
    int3 q2 = int3(clamp(i + int2(0, 1), int2(0, 0), hi), 0);
    int3 q3 = int3(clamp(i + int2(1, 1), int2(0, 0), hi), 0);
    float3 n = max(lerp(lerp(gPic.Load(q0).rgb, gPic.Load(q1).rgb, f.x), lerp(gPic.Load(q2).rgb, gPic.Load(q3).rgb, f.x), f.y), 0.0);
    float3 b = max(lerp(lerp(gBase.Load(q0).rgb, gBase.Load(q1).rgb, f.x), lerp(gBase.Load(q2).rgb, gBase.Load(q3).rgb, f.x), f.y), 0.0);
    float3 r = (n + 0.01) / (b + 0.01);
    // (x + e) * r - e where x is positive. A colour outside BT.709 has a negative channel here: that part stays as it is,
    // and with nothing changed (r = 1) the frame comes out as it went in.
    float3 v = x + (max(x, 0.0) + 0.01) * (r - 1.0);
    gLin[id.xy] = float4(v, 1.0);
    gAfter[id.xy] = float4(v, 1.0);
}
)";
// mid (see AFTER TONE MAP): that, with what the pass after the upscaler changed (the same size: the difference of the
//     positive parts is simply added), as an HDR10 signal, twice: into `pq` and `pqb`.
const char kNrMid[] = R"(
Texture2D<float4> gLin : register(t3);
Texture2D<float4> gAfter : register(t4);
RWTexture2D<float4> gPq : register(u0);
RWTexture2D<float4> gPqb : register(u1);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= sw || id.y >= sh) return;
    int3 q = int3(id.xy, 0);
    float3 l = gLin.Load(q).rgb;
    float3 v = l + max(gAfter.Load(q).rgb, 0.0) - max(l, 0.0);
    float3 c = saturate(encode(v));
    gPq[id.xy] = float4(c, 1.0);
    gPqb[id.xy] = float4(c, 1.0);
}
)";
// out: all of it together, back to the frame's signal, into `fin`.
const char kNrOut[] = R"(
Texture2D<float4> gSrc : register(t0);
Texture2D<float4> gLin : register(t3);
Texture2D<float4> gAfter : register(t4);
Texture2D<float4> gPq : register(t5);
Texture2D<float4> gPqb : register(t6);
RWTexture2D<float4> gOut : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= sw || id.y >= sh) return;
    int3 q = int3(id.xy, 0);
    float3 l = gLin.Load(q).rgb;
    float3 v = l + max(gAfter.Load(q).rgb, 0.0) - max(l, 0.0);
    if (tm != 0u) v += max(decode(gPq.Load(q).rgb), 0.0) - max(decode(gPqb.Load(q).rgb), 0.0);
    gOut[id.xy] = float4(encode(v), gSrc.Load(q).a);
}
)";
struct Nr
{
    Ptr<ID3D12Resource> pic, base, fin;      // see above (pic and base at the stand-in's input size, fin at the frame's)
    Ptr<ID3D12Resource> lin, pq, pqb;        // see AT THE FRAME'S SIZE and AFTER TONE MAP (all at the frame's size)
    // 0..3 the frames | 4 pic, 5 base (written) | 6 pic, 7 base, 8 lin, 9 the stand-in's output, 10 pq, 11 pqb (read) |
    // 12 lin, 13 the stand-in's output (written) | 14 pq, 15 pqb (written) | 16, 17 fin (written)
    Ptr<ID3D12DescriptorHeap> heap;
    Ptr<ID3D12RootSignature> signature;
    Ptr<ID3D12PipelineState> pso_in, pso_up, pso_mid, pso_out;
    UINT step = 0, w = 0, h = 0, fw4 = 0, fh4 = 0, hdr10 = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE at(UINT i) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE c = heap->GetCPUDescriptorHandleForHeapStart();
        c.ptr += static_cast<SIZE_T>(i) * step;
        return c;
    }
    // The stand-in's output (made anew when the stand-in is): the frame's size, R16G16B16A16_FLOAT.
    void attach(ID3D12Device *device, ID3D12Resource *after)
    {
        device->CreateShaderResourceView(after, nullptr, at(9));
        device->CreateUnorderedAccessView(after, nullptr, nullptr, at(13));
    }
    // False = not available (said in the log by the caller).
    bool init(ID3D12Device *device, DXGI_FORMAT format, bool is_hdr10, UINT pw, UINT ph, UINT full_w, UINT full_h, UINT ring,
              ID3D12Resource *const *frames, ID3D12Resource *after)
    {
        if (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R10G10B10A2_UNORM) return false;
        w = pw; h = ph; fw4 = full_w; fh4 = full_h; hdr10 = is_hdr10 ? 1u : 0u;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        const auto make = [&](UINT tw, UINT th, DXGI_FORMAT tf, Ptr<ID3D12Resource> &out, const wchar_t *name) {
            D3D12_RESOURCE_DESC td = {};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = tw; td.Height = th; td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = tf;
            td.SampleDesc.Count = 1;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(out.put())))) return false;
            out->SetName(name);
            return true;
        };
        if (!make(pw, ph, DXGI_FORMAT_R16G16B16A16_FLOAT, pic, L"mgpu_host DLSS 5 relay: the picture in linear light") ||
            !make(pw, ph, DXGI_FORMAT_R16G16B16A16_FLOAT, base, L"mgpu_host DLSS 5 relay: the same before the add-on") ||
            !make(full_w, full_h, DXGI_FORMAT_R16G16B16A16_FLOAT, lin, L"mgpu_host DLSS 5 relay: the frame in linear light") ||
            !make(full_w, full_h, DXGI_FORMAT_R16G16B16A16_FLOAT, pq, L"mgpu_host DLSS 5 relay: the frame as an HDR10 signal") ||
            !make(full_w, full_h, DXGI_FORMAT_R16G16B16A16_FLOAT, pqb, L"mgpu_host DLSS 5 relay: the same before the add-on (HDR10)") ||
            !make(full_w, full_h, format, fin, L"mgpu_host DLSS 5 relay: the frame with the add-on's change")) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 19;   // 18: the HUD-less frame as "the frame" (see THE HUD-LESS FRAME; attach_hl)
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.put())))) return false;
        step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (UINT k = 0; k < 4u; ++k) device->CreateShaderResourceView(frames[k < ring ? k : 0u], nullptr, at(k));
        device->CreateShaderResourceView(frames[0], nullptr, at(18));   // until attach_hl
        device->CreateUnorderedAccessView(pic.get(), nullptr, nullptr, at(4));
        device->CreateUnorderedAccessView(base.get(), nullptr, nullptr, at(5));
        device->CreateShaderResourceView(pic.get(), nullptr, at(6));
        device->CreateShaderResourceView(base.get(), nullptr, at(7));
        device->CreateShaderResourceView(lin.get(), nullptr, at(8));
        device->CreateShaderResourceView(pq.get(), nullptr, at(10));
        device->CreateShaderResourceView(pqb.get(), nullptr, at(11));
        device->CreateUnorderedAccessView(lin.get(), nullptr, nullptr, at(12));
        device->CreateUnorderedAccessView(pq.get(), nullptr, nullptr, at(14));
        device->CreateUnorderedAccessView(pqb.get(), nullptr, nullptr, at(15));
        device->CreateUnorderedAccessView(fin.get(), nullptr, nullptr, at(16));
        device->CreateUnorderedAccessView(fin.get(), nullptr, nullptr, at(17));
        attach(device, after);
        D3D12_DESCRIPTOR_RANGE ranges[3] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors = 1; ranges[0].BaseShaderRegister = 0;   // t0
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[1].NumDescriptors = 6; ranges[1].BaseShaderRegister = 1;   // t1..t6
        ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ranges[2].NumDescriptors = 2; ranges[2].BaseShaderRegister = 0;   // u0, u1
        D3D12_ROOT_PARAMETER root[4] = {};
        for (int i = 0; i < 3; ++i)
        {
            root[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            root[i].DescriptorTable.NumDescriptorRanges = 1;
            root[i].DescriptorTable.pDescriptorRanges = &ranges[i];
        }
        root[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root[3].Constants.Num32BitValues = 8;
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 4;
        rd.pParameters = root;
        Ptr<ID3DBlob> blob, errors;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()))) return false;
        if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put())))) return false;
        const auto build = [&](const char *body, const char *name, Ptr<ID3D12PipelineState> &out) {
            std::string text = std::string(kNrCommon) + body;
            Ptr<ID3DBlob> code, cerr;
            if (FAILED(D3DCompile(text.data(), text.size(), name, nullptr, nullptr, "main", "cs_5_0", 0, 0, code.put(), cerr.put())))
            {
                if (cerr.get() != nullptr) Log("DLSS 5 relay: the %s shader did not compile: %.400s", name, static_cast<const char *>(cerr->GetBufferPointer()));
                return false;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
            pd.pRootSignature = signature.get();
            pd.CS.pShaderBytecode = code->GetBufferPointer();
            pd.CS.BytecodeLength = code->GetBufferSize();
            return SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(out.put())));
        };
        return build(kNrIn, "in", pso_in) && build(kNrUp, "up", pso_up) && build(kNrMid, "mid", pso_mid) && build(kNrOut, "out", pso_out);
    }
    void bind(ID3D12GraphicsCommandList *list, ID3D12PipelineState *pso, UINT k, UINT uav, int white_nits, UINT tm = 0u)
    {
        ID3D12DescriptorHeap *heaps[] = { heap.get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(signature.get());
        list->SetPipelineState(pso);
        const D3D12_GPU_DESCRIPTOR_HANDLE start = heap->GetGPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE a = start, b = start, c = start;
        a.ptr += static_cast<UINT64>(k) * step;
        b.ptr += static_cast<UINT64>(6u) * step;
        c.ptr += static_cast<UINT64>(uav) * step;
        list->SetComputeRootDescriptorTable(0, a);
        list->SetComputeRootDescriptorTable(1, b);
        list->SetComputeRootDescriptorTable(2, c);
        const float white = static_cast<float>(white_nits < 40 ? 40 : (white_nits > 1000 ? 1000 : white_nits));
        UINT constants[8] = { fw4, fh4, w, h, hdr10, 0u, tm, 0u };
        memcpy(&constants[5], &white, sizeof white);
        list->SetComputeRoot32BitConstants(3, 8, constants, 0);
    }
    // see THE HUD-LESS FRAME: "the frame" k = 18 is the HUD-less one from then on
    void attach_hl(ID3D12Device *device, ID3D12Resource *hlo) { device->CreateShaderResourceView(hlo, nullptr, at(18)); }
    // 1: the frame of set k into pic and base (both in UNORDERED_ACCESS; the frame is readable)
    void in(ID3D12GraphicsCommandList *list, UINT k, int white_nits)
    {
        bind(list, pso_in.get(), k, 4u, white_nits);
        list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    }
    // up: the frame of set k, pic and base (readable) into lin and the stand-in's output (both in UNORDERED_ACCESS)
    void up(ID3D12GraphicsCommandList *list, UINT k, int white_nits)
    {
        bind(list, pso_up.get(), k, 12u, white_nits);
        list->Dispatch((fw4 + 7) / 8, (fh4 + 7) / 8, 1);
    }
    // mid: lin and the stand-in's output (readable) into pq and pqb (both in UNORDERED_ACCESS)
    void mid(ID3D12GraphicsCommandList *list, UINT k, int white_nits)
    {
        bind(list, pso_mid.get(), k, 14u, white_nits);
        list->Dispatch((fw4 + 7) / 8, (fh4 + 7) / 8, 1);
    }
    // out: lin and the stand-in's output (readable; with tm, pq and pqb too) into fin (in UNORDERED_ACCESS)
    void out(ID3D12GraphicsCommandList *list, UINT k, int white_nits, bool tm)
    {
        bind(list, pso_out.get(), k, 16u, white_nits, tm ? 1u : 0u);
        list->Dispatch((fw4 + 7) / 8, (fh4 + 7) / 8, 1);
    }
};

// ---- THE HUD-LESS FRAME (2026-12-05) ----
// Frame generation smears the HUD: the add-on that makes the frames gets the finished frame, HUD and all, and nothing
// else that would say where the HUD is. Games with their own DLSS frame generation tell it with a "HUD-less colour"
// (Streamline's BufferType 2): the same picture without the HUD; frame generation keeps what differs between the two
// as it is in the newest frame instead of moving it. Crimson Desert tells nothing while its own frame generation is
// off (the census of 2026-12-05). So the MGPU Link add-on takes the game's picture right after its tone mapping, where
// "RenoDX - Crimson Desert" puts its After Tone Map pass - the scene finished, the HUD not drawn yet - and it comes here
// beside the frame, in h<k> (MGPU_LINK_HAS_HUDLESS on the slot). Per frame that has it, with the panel's switch on:
//   in:   copied into `hlo` (this program's), and the frame's pixels that differ from it are counted on the way.
//   test: the share of the frame that differs, as the frame before measured it (that frame's GPU work is finished: the
//         loop waits for it). Under 35 percent it is the frame without its HUD and is used; above, it is not (a menu
//         drawn over everything, or a picture that is not what it should be: then the frame goes as before).
//   used: `hlo` is tagged for frame generation as the HUD-less colour (see TagWithHudLess). With an add-on's DLSS 5
//         (the relay) the HUD-less picture goes into DLSS 5 in place of the frame, and afterwards (comp): `hlo` = that
//         result, and the frame shown = that result where the frame equals the HUD-less picture, the frame itself
//         where they differ (the HUD) - so DLSS 5 never works on the HUD, and frame generation's two pictures differ
//         by the HUD alone. A HUD drawn see-through shows the frame there, without DLSS 5 under it.
// ---- HUD EDGES (2026-12-13) ----
// With the HUD-less frame frame generation finds the HUD itself, from where the two pictures differ. The edges of
// every HUD mark (anti-aliasing, a soft shadow or glow) differ only a little: told as scene, they were moved with it -
// a trail around every letter and the minimap (Crimson Desert, the user's report). With the panel's "HUD 경계 여유"
// above 0, frame generation is told the HUD a second way beside the HUD-less colour: UI colour and alpha (BufferType
// 23), the HUD as these two pictures say it widened by that many pixels - there frame generation shows the newest
// frame's own pixels. Made on the GPU in four steps (kHlEdge): which 4x4 blocks differ at all (mark), that widened
// across and then down (blocks: the pixels rounded up to 4), and the UI colour and alpha at full size (the frame's own
// colour where the widened HUD is). The 4K frame is read once; the widening works on a picture 16 times smaller.
const char kHlEdge[] = R"(
Texture2D<float4> gCol : register(t0);
Texture2D<float4> gHl : register(t1);
RWTexture2D<float4> gUio : register(u3);
RWTexture2D<uint> gMa : register(u4);
RWTexture2D<uint> gMb : register(u5);
RWTexture2D<float4> gShow : register(u6);
cbuffer params : register(b0) { uint w; uint h; float thr; uint mode; uint cols; uint r; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint qw = (w + 3u) >> 2, qh = (h + 3u) >> 2;
    if (mode == 4u)
    {
        if (id.x >= qw || id.y >= qh) return;
        uint m = 0u;
        [unroll] for (uint y = 0u; y < 4u; ++y)
        [unroll] for (uint x = 0u; x < 4u; ++x)
        {
            const int3 q = int3(min(id.x * 4u + x, w - 1u), min(id.y * 4u + y, h - 1u), 0);
            if (any(abs(gCol.Load(q).rgb - gHl.Load(q).rgb) > thr)) m = 1u;
        }
        gMa[id.xy] = m;
    }
    else if (mode == 5u)
    {
        if (id.x >= qw || id.y >= qh) return;
        uint m = 0u;
        for (int d = -int(r); d <= int(r); ++d) m |= gMa[uint2(uint(clamp(int(id.x) + d, 0, int(qw) - 1)), id.y)];
        gMb[id.xy] = m;
    }
    else if (mode == 6u)
    {
        if (id.x >= qw || id.y >= qh) return;
        uint m = 0u;
        for (int d = -int(r); d <= int(r); ++d) m |= gMb[uint2(id.x, uint(clamp(int(id.y) + d, 0, int(qh) - 1)))];
        gMa[id.xy] = m;
    }
    else
    {
        if (id.x >= w || id.y >= h) return;
        const float a = gMa[id.xy >> 2] != 0u ? 1.0 : 0.0;
        const float3 c = gCol.Load(int3(id.xy, 0)).rgb;
        gUio[id.xy] = float4(c * a, a);
        // a test (HostHudEdgeShow; cols = 1 here): the picture with the widened HUD tinted magenta, for the back buffer
        if (cols == 1u) gShow[id.xy] = float4(lerp(c, float3(0.58, 0.0, 0.58), a * 0.6), 1.0);
    }
}
)";
const char kHl[] = R"(
Texture2D<float4> gCol : register(t0);
Texture2D<float4> gHl : register(t1);
RWTexture2D<float4> gHlo : register(u0);
RWByteAddressBuffer gCnt : register(u1);
RWTexture2D<float4> gFin : register(u2);
RWTexture2D<float4> gUio : register(u3);
cbuffer params : register(b0) { uint w; uint h; float thr; uint mode; uint cols; };
groupshared uint gs;
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0u) gs = 0u;
    GroupMemoryBarrierWithGroupSync();
    const bool inside = id.x < w && id.y < h;
    if (inside)
    {
        int3 q = int3(id.xy, 0);
        float4 c = gCol.Load(q);
        float4 l = gHl.Load(q);
        const bool hud = any(abs(c.rgb - l.rgb) > thr);
        if (mode == 8u)
        {   // see WHERE THE HUD STANDS: the count alone, of the layer as it came; marks of colour alone as well
            const uint v = uint(round(l.r * 1023.0)) | (uint(round(l.g * 1023.0)) << 10) | (uint(round(l.b * 1023.0)) << 20) | (uint(round(l.a * 3.0)) << 30);
            if ((v >> 24) != 0u || max(v & 255u, max((v >> 8) & 255u, (v >> 16) & 255u)) > 24u) InterlockedAdd(gs, 1u);
        }
        else if (mode == 2u || mode == 3u)
        {   // THE UI LAYER: h<k> holds the game's R8G8B8A8 HUD layer, byte for byte, in a texture of the frame's format
            // (R10G10B10A2): its alpha is the top byte of the 32 bits = the 2 bits of A and the top 6 of B. UI colour and
            // alpha for frame generation: the frame's own colour where the HUD is.
            // 2026-12-06 (the dumps of 02:50): the final pass also darkens a pixel or two below and right of each HUD
            // mark (a drop shadow the layer does not hold: alpha 0 there). Told as scene, frame generation moved those
            // dark edges with the scene - the crosshair's trail. So, with the panel's switch (mode 3, HostUiShadow=1),
            // a pixel within 2 of any HUD pixel is HUD. Seen in Cyberpunk 2077 only, so it is off unless switched on
            // (mode 2: this pixel alone, one read - the 25 reads a pixel are not spent where no game needs them).
            // Either way HUD is whole (alpha 1): frame generation shows the newest frame's own pixel there.
            const uint own = uint(round(l.a * 3.0)) * 64u + (uint(round(l.b * 1023.0)) >> 4);   // the top byte: alpha
            uint amax = own;
            if (mode == 3u)
            {
                [unroll] for (int dy = -2; dy <= 2; ++dy)
                [unroll] for (int dx = -2; dx <= 2; ++dx)
                {
                    const int2 p = clamp(int2(id.xy) + int2(dx, dy), int2(0, 0), int2(int(w) - 1, int(h) - 1));
                    const float4 n = gHl.Load(int3(p, 0));
                    amax = max(amax, uint(round(n.a * 3.0)) * 64u + (uint(round(n.b * 1023.0)) >> 4));
                }
            }
            const float al = amax != 0u ? 1.0 : 0.0;
            gUio[id.xy] = float4(c.rgb * al, al);
            if (own != 0u) InterlockedAdd(gs, 1u);
        }
        else if (mode == 0u)
        {
            gHlo[id.xy] = float4(l.rgb, c.a);
            if (hud) InterlockedAdd(gs, 1u);
        }
        else
        {
            float4 f = gFin[id.xy];
            gHlo[id.xy] = f;
            if (hud) gFin[id.xy] = c;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0u && gs != 0u)
    {
        gCnt.InterlockedAdd(0, gs);
        // THE HUD REGION IN TILES: the same count for the tile of 128 pixels this group of 8 lies in (cols = tiles in
        // a row; 0 = not counted). The first thread's id is the group's corner.
        if (cols != 0u) gCnt.InterlockedAdd(4u + 4u * ((id.y >> 7) * cols + (id.x >> 7)), gs);
    }
}
)";
// ---- WHERE THE HUD STANDS (2026-12-25; Cyberpunk 2077 alone; HostUiPlace=0 in mgpu.ini: as before) ----
// "Ghosts at the crosshair, and marks like 1.7KM tremble when the view turns" - in v1.1.4 as well. Three kept frames of the game,
// each with its HUD layer and the scene without the HUD, show what frame generation was told wrongly (red in the comparison: HUD it
// was not told of, 37 percent of the HUD's strong pixels):
//  1. The game bends its layer over the scene (a point at x, y from -1 to 1 comes to x (1 + 0.01 y y), y (1 + 0.09 x x)): up to 70
//     pixels in the corners. The place was taken as it is in the layer, right in the middle and wrong for all the rest.
//  2. The shadow of a mark reaches 3 pixels to the right and 2 down; 2 all around were taken, so the last column stayed in the scene
//     and went with it: the dark ghost beside the crosshair. And marks of colour alone (no alpha) were not taken at all.
//  3. The light the game lays around a mark (some 30 pixels, on a dark place far brighter than the scene) was left in the scene.
// And a mark of the world (a distance, a door) goes over the screen with the scene; told as HUD it stood still for the pictures made
// and jumped with the game's own, 39 times a second. It is told as scene now: it moves in every picture as what is behind it does.
//  - A mark moves if what is marked around it is not where it was while the view turns (two frames on end); digits, a panel that
//    comes up, the map that turns are none. One that points at something out of sight is held at the screen's end by the game: HUD.
//  - The light: reckoned from the layer (each colour's share measured on kept frames), HUD where it is more than half of what
//    is seen there. On a bright scene that is nowhere: no box that stands still around the crosshair.
const char kPlace[] = R"(
Texture2D<float4> gCol : register(t0);
Texture2D<float4> gHl : register(t1);
RWTexture2D<uint> gMa : register(u0);
RWTexture2D<uint> gMb : register(u1);
RWTexture2D<uint> gMc : register(u2);
RWTexture2D<uint> gQt : register(u3);
RWTexture2D<uint> gCl : register(u4);
RWTexture2D<uint> gQa : register(u5);
RWTexture2D<uint> gQb : register(u6);
RWTexture2D<float4> gUio : register(u7);
cbuffer params : register(b0) { uint w; uint h; uint mode; uint r; float kx; float ky; };
// where in the layer the pixel p of the frame comes from
int2 layer(float2 p)
{
    const float2 c = 0.5 * float2(w, h);
    const float2 f = (p + 0.5 - c) / c;
    float2 q = f;
    [unroll] for (int i = 0; i < 3; ++i) q = float2(f.x / (1.0 + kx * q.y * q.y), f.y / (1.0 + ky * q.x * q.x));
    return clamp(int2(q * c + c), int2(0, 0), int2(int(w) - 1, int(h) - 1));
}
// the layer's four bytes at the pixel p of the frame
uint bytes(int2 p)
{
    const float4 n = gHl.Load(int3(layer(float2(p)), 0));
    return uint(round(n.r * 1023.0)) | (uint(round(n.g * 1023.0)) << 10) | (uint(round(n.b * 1023.0)) << 20) | (uint(round(n.a * 3.0)) << 30);
}
// the same, and its faint letters too: colour with hardly a veil (they stayed in the scene and were turned with it)
bool covers_faint(int2 p)
{
    const uint v = bytes(p);
    return (v >> 24) >= 28u || max(v & 255u, max((v >> 8) & 255u, (v >> 16) & 255u)) > 24u;
}
// (gCl: 15: how long it still counts as moving; 16: something moved in the frame before; from bit 8: how far the scene went, in pixels, since the marks in this cell changed)
bool goes(uint v) { return (v & 15u) != 0u && (v >> 8) < 160u; }
// a mark up to 4 left and 3 up of q, or 2 right and 2 down: q is on it, or in its shadow (1: the HUD's, 65536: one that
// goes with the scene; want: those there are at all around here)
uint marked(int2 q, uint want)
{
    uint on = 0u;
    [loop] for (int e = 0; e < 42 && on != want; ++e)
    {
        const int2 n = clamp(q + int2(e % 7 - 4, e / 7 - 3), int2(0, 0), int2(int(w) - 1, int(h) - 1));
        on |= (gMa[uint2(n) >> 2] >> (uint(n.x & 3) + 4u * uint(n.y & 3))) & 0x10001u;
    }
    return on;
}
// three colours of 0..1 in one number, ten bits each of the square root (the light is faint)
uint pack3(float3 v) { const float3 q = round(sqrt(saturate(v)) * 1023.0); return uint(q.x) | (uint(q.y) << 10) | (uint(q.z) << 20); }
float3 unpack3(uint v) { const float3 q = float3(float(v & 1023u), float((v >> 10) & 1023u), float((v >> 20) & 1023u)) / 1023.0; return q * q; }
float nits1(float v) { const float p = pow(saturate(v), 1.0 / 78.84375); return 10000.0 * pow(max(p - 0.8359375, 0.0) / (18.8515625 - 18.6875 * p), 1.0 / 0.1593017578125); }
)"
R"([numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint qw = (w + 3u) >> 2, qh = (h + 3u) >> 2;
    if (mode != 17u && (id.x >= qw || id.y >= qh)) return;
    if (mode == 15u)
    {   // the pixels with the HUD on them, one bit each
        uint bits = 0u;
        [loop] for (uint i = 0u; i < 16u; ++i) if (covers_faint(int2(id.xy * 4u + uint2(i & 3u, i >> 2)))) bits |= 1u << i;
        gMa[id.xy] = bits;
    }
    else if (mode == 16u)
    {   // and those its shadow falls on
        uint close = 0u;
        [unroll] for (int b = 0; b < 9; ++b) close |= gMa[uint2(clamp(int2(id.xy) + int2(b % 3 - 1, b / 3 - 1), int2(0, 0), int2(int(qw) - 1, int(qh) - 1)))];
        uint bits = 0u;
        if (close != 0u)
        {
            const uint want = ((close & 0xFFFFu) != 0u ? 1u : 0u) | ((close >> 16) != 0u ? 0x10000u : 0u);
            [loop] for (uint i = 0u; i < 16u; ++i) bits |= marked(int2(id.xy * 4u + uint2(i & 3u, i >> 2)), want) << i;
        }
        gMb[id.xy] = bits;
    }
    else if (mode == 21u)
    {   // in each cell of 4 x 4 blocks, the pixels marked in this frame or the one before, and those in one of them alone
        uint all_of = 0u, one_of = 0u, before = 0u;
        [loop] for (uint i = 0u; i < 16u; ++i)
        {
            const uint2 q = id.xy * 4u + uint2(i & 3u, i >> 2);
            const uint a = gMa[q], b = gMc[q];
            all_of += countbits(a | b); one_of += countbits(a ^ b); before += countbits(b);
        }
        gQt[id.xy] = all_of | (one_of << 10) | (before << 20) | ((gCl[id.xy] >> 8) >= 160u ? 1u << 30 : 0u);   // bit 30: a proven panel
    }
    else if (mode == 22u)
    {   // a mark moves if what is marked around it (15 x 11 cells, proven panels apart) is not where it was
        uint all_of = 0u, one_of = 0u, had = 0u, sure = 0u, beside = 0u, full = 0u, panel = 0u;
        float3 middle = float3(0.0, 0.0, 0.0);
        [loop] for (int y = -5; y <= 5; ++y)
        [loop] for (int x = -7; x <= 7; ++x)
        {
            const int2 q = int2(id.xy) + int2(x, y);
            if (q.x >= 0 && q.y >= 0) { const uint v = gQt[uint2(q)]; if ((v >> 30) == 0u) { const float now_here = max(2.0 * float(v & 1023u) - float((v >> 10) & 1023u) - float((v >> 20) & 1023u), 0.0); middle += float3(float(q.x) * 16.0 + 8.0, float(q.y) * 16.0 + 8.0, 1.0) * now_here; } if ((v & 1023u) >= 250u) ++full; if ((v & 1048575u) >= 250u && (v & 1048575u) <= 256u) continue; if ((v >> 30) == 0u) { all_of += v & 1023u; one_of += (v >> 10) & 1023u; had += (v >> 20) & 1023u; } else { sure += v & 1023u; if ((v & 1023u) != 0u) ++panel; if (abs(x) <= 4 && abs(y) <= 4 && (v & 1023u) != 0u) ++beside; } }
        }
        // and once it moved it goes on doing so until 8 frames of a view that turns (r: 32768) have left it where it was: a
        // mark that hardly moves for a frame must not change sides, it would blink (14:59)
        const uint was = gCl[id.xy], left = was & 15u, own = gQt[id.xy], mine = own & 1023u, changed = (own >> 10) & 1023u, before = (own >> 20) & 1023u;
        // A mark that goes with the scene goes in every frame, digits change once and a panel comes up once: it takes two frames
        // after one another (16: there was a change in the one before). What only came up, with next to nothing gone from
        // around it, did not move - unless the view turned so far that the place it came from is out of reach here: then once does, if it is not in a panel.
        const uint px = (r >> 16) & 255u, came = all_of - had, gone = one_of - came;
        const bool here = gone * 8u > came, moved = one_of * 4u > all_of;
        // Nor is a drawing that turns within its frame a mark: with 14 cells and more filled whole around it (the map: 22 to 165, a
        // distance: 2) it is a panel (18:31: a piece of the map was cut out).
        // And a mark close to a panel or over it (3 of its cells and more within reach) stands still with it: the cells the two share cannot
        // be told apart, and one half of "50M" stayed with the key while the other went on (20:02).
        // Nor does one that points at something out of sight: the game holds it at the screen's end (its middle always 97 pixels of 3840 from the
        // left, 92 of 2160 from the bottom, in the layer) and moves it along there, some other way than the scene goes, even against it. Taken
        // along with the scene it was thrown back at each frame: it trembled (20:49).
        bool at_end = false;
        if (ky > 0.0 && middle.z > 40.0)
        {
            const int2 m = layer(float2(middle.x, middle.y) / middle.z);
            const float2 in_by = float2(min(float(m.x), float(w) - float(m.x)) * 3840.0 / float(w), min(float(m.y), float(h) - float(m.y)) * 2160.0 / float(h));
            at_end = in_by.x < 112.0 || in_by.y < 112.0;
        }
        const uint now = all_of <= 40u || full >= 14u || panel >= 3u || at_end ? 0u : moved ? (left != 0u || (here ? (was & 16u) != 0u : px >= 60u && sure < came) ? 24u : 16u)
                       : left != 0u && (r & 32768u) != 0u && one_of * 16u < all_of ? left - 1u : left;
        // A panel is told by its own cells: the scene went by for 160 pixels and more, and the marks in the cell stayed as they
        // were (no mark that moves can do that, it is not that large). Then a mark that passes beside it or over it changes
        // nothing (15:39: the keys at the lower left were torn by a distance beside them), and digits that change in it take only
        // a little of the proof away, and only while the view turns (15:50: the rounds left would have been torn at every shot).
        // The cell without any marks ends it. A cell that is full (the middle of an icon) shows no change whatever moves: it is no
        // proof, neither here nor in the sums above (17:32: of a mark at the left edge the middle stayed, the rest went); it goes with
        // the cells at its rim (beside: those of them that are proven).
        uint still = was >> 8, lost = 0u;
        if (mine == 0u) still = 0u;
        else if (mine >= 250u && changed == 0u) still = beside != 0u ? 160u : 0u;
        else if (still == 160u && changed != 0u) still = 0u;       // it was full and is not any more: its proof was not its own
        else if (still >= 160u)
        {   // (32: it lost its marks in the frame before as well - that is no digit, a mark that was at rest here goes away)
            lost = (mine - changed) * 2u < before && px != 0u ? 32u : 0u;
            still = min(still + px, 255u) - (lost == 0u ? 0u : (was & 32u) != 0u ? 64u : 4u);
        }
        else still = changed * 32u > mine ? 0u : min(still + px, 255u);
        gCl[id.xy] = now | lost | (still << 8);
    }
    else if (mode == 23u)
    {   // the marks are kept for the next frame, and those that move are told apart from here on (the upper sixteen bits)
        const uint m = gMa[id.xy];
        gMc[id.xy] = m;
        if (m != 0u && goes(gCl[id.xy >> 2])) gMa[id.xy] = m << 16;
    }
    else if (mode == 18u)
    {   // the layer as the frame shows it, a quarter of the size, in light; without the marks that go with the scene
        float3 sum = float3(0.0, 0.0, 0.0);
        [branch] if ((gMa[id.xy] & 0xFFFFu) != 0u)
        {
            [loop] for (uint i = 0u; i < 16u; ++i)
            {
                const uint v = bytes(int2(id.xy * 4u + uint2(i & 3u, i >> 2)));
                sum += float3(pow(float(v & 255u) / 255.0, 2.2), pow(float((v >> 8) & 255u) / 255.0, 2.2), pow(float((v >> 16) & 255u) / 255.0, 2.2));
            }
        }
        gQa[id.xy] = pack3(sum / 16.0);
    }
    else if (mode == 19u || mode == 20u)
    {   // blurred by four of these pixels: across, then down
        float3 sum = float3(0.0, 0.0, 0.0);
        float n = 0.0;
        [loop] for (int d = -11; d <= 11; ++d)
        {
            const float g = exp(-float(d * d) / 32.0);
            const int2 q = clamp(int2(id.xy) + (mode == 19u ? int2(d, 0) : int2(0, d)), int2(0, 0), int2(int(qw) - 1, int(qh) - 1));
            uint v;
            if (mode == 19u) v = gQa[uint2(q)]; else v = gQb[uint2(q)];
            sum += unpack3(v) * g; n += g;
        }
        if (mode == 19u) gQb[id.xy] = pack3(sum / n); else gQa[id.xy] = pack3(sum / n);
    }
    else if (mode == 17u)
    {   // UI colour and alpha for frame generation: the frame's own colour where the HUD is
        if (id.x >= w || id.y >= h) return;
        const float3 c = gCol.Load(int3(id.xy, 0)).rgb;
        const uint here = gMb[id.xy >> 2] >> ((id.x & 3u) + 4u * (id.y & 3u));
        float al = (here & 1u) != 0u ? 1.0 : 0.0;
        [branch] if (al == 0.0 && (here & 0x10000u) == 0u && (r & 1u) != 0u)
        {   // beside it: its light, between the four nearest
            const float2 at = (float2(id.xy) + 0.5) * 0.25 - 0.5, lo = floor(at), t = at - lo;
            uint v[4];
            uint some = 0u;
            [unroll] for (int k = 0; k < 4; ++k)
            {
                v[k] = gQa[uint2(clamp(int2(lo) + int2(k & 1, k >> 1), int2(0, 0), int2(int(qw) - 1, int(qh) - 1)))];
                some |= v[k];
            }
            [branch] if (some != 0u)
            {
                const float3 g = lerp(lerp(unpack3(v[0]), unpack3(v[1]), t.x), lerp(unpack3(v[2]), unpack3(v[3]), t.x), t.y);
                const float both = min(g.x, g.y);
                const float laid = g.x * 58.2 + both * 84.0 + g.y * 15.5 + g.z * 7.6;
                if (laid > 0.3 && laid > 0.5 * (nits1(c.r) + nits1(c.g) + nits1(c.b))) al = 1.0;
            }
        }
        gUio[id.xy] = float4(c * al, al);
    }
}
)";
struct UiPlace
{
    bool ok = false, light = false;            // light: the frame is HDR10, the light can be reckoned
    UINT w = 0, h = 0, step = 0, view_px = 0;  // view_px: how far the view turned since the frame before, in pixels (200 at most; 0: not)
    Ptr<ID3D12Resource> t[7];                  // ma, mb, mc, qt, cl, qa, qb: a quarter of the size, 32 bits; they stay UNORDERED_ACCESS
    Ptr<ID3D12DescriptorHeap> heap;
    Ptr<ID3D12RootSignature> signature;
    Ptr<ID3D12PipelineState> pso;
    bool init(ID3D12Device *d, UINT fw, UINT fh, UINT ring, ID3D12Resource *const *frames, ID3D12Resource *const *hls, ID3D12Resource *uio)
    {
        w = fw; h = fh;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = (fw + 3u) / 4u; td.Height = (fh + 3u) / 4u; td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R32_UINT; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        for (auto &x : t)
            if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(x.put())))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 16; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.put())))) return false;
        step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE c = heap->GetCPUDescriptorHandleForHeapStart(); c.ptr += static_cast<SIZE_T>(i) * step; return c; };
        for (UINT k = 0; k < 4u; ++k)          // set k: its frame and its layer, side by side
        {
            d->CreateShaderResourceView(frames[k < ring ? k : 0u], nullptr, at(2u * k));
            d->CreateShaderResourceView(hls[k < ring ? k : 0u], nullptr, at(2u * k + 1u));
        }
        for (UINT i = 0; i < 7u; ++i) d->CreateUnorderedAccessView(t[i].get(), nullptr, nullptr, at(8u + i));
        d->CreateUnorderedAccessView(uio, nullptr, nullptr, at(15));
        D3D12_DESCRIPTOR_RANGE range[2] = {};
        range[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; range[0].NumDescriptors = 2;
        range[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; range[1].NumDescriptors = 8;
        D3D12_ROOT_PARAMETER root[3] = {};
        for (int i = 0; i < 2; ++i) { root[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; root[i].DescriptorTable.NumDescriptorRanges = 1; root[i].DescriptorTable.pDescriptorRanges = &range[i]; }
        root[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; root[2].Constants.Num32BitValues = 6;
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 3; rd.pParameters = root;
        Ptr<ID3DBlob> blob, errors, code, cerr;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()))) return false;
        if (FAILED(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put())))) return false;
        if (FAILED(D3DCompile(kPlace, sizeof(kPlace) - 1, "place", nullptr, nullptr, "main", "cs_5_0", 0, 0, code.put(), cerr.put())))
        {
            if (cerr.get() != nullptr) Log("where the HUD stands: its shader did not compile: %.400s", static_cast<const char *>(cerr->GetBufferPointer()));
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = signature.get();
        pd.CS.pShaderBytecode = code->GetBufferPointer(); pd.CS.BytecodeLength = code->GetBufferSize();
        if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(pso.put())))) return false;
        ok = true;
        return true;
    }
    // Set k's frame and layer readable, uio in UNORDERED_ACCESS (inside Hl::ui): UI colour and alpha into uio.
    void run(ID3D12GraphicsCommandList *list, UINT k)
    {
        const UINT qw = (w + 3u) / 4u, qh = (h + 3u) / 4u, cw = (qw + 3u) / 4u, ch = (qh + 3u) / 4u;
        ID3D12DescriptorHeap *heaps[] = { heap.get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(signature.get());
        list->SetPipelineState(pso.get());
        D3D12_GPU_DESCRIPTOR_HANDLE a = heap->GetGPUDescriptorHandleForHeapStart(), b = a;
        a.ptr += static_cast<UINT64>(2u * (k < 4u ? k : 0u)) * step;
        b.ptr += static_cast<UINT64>(8u) * step;
        list->SetComputeRootDescriptorTable(0, a);
        list->SetComputeRootDescriptorTable(1, b);
        D3D12_RESOURCE_BARRIER all = {};       // every step reads what the one before wrote
        all.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        const auto go = [&](UINT mode, UINT r, UINT gx, UINT gy)
        {
            UINT c[6] = { w, h, mode, r, 0u, 0u };
            const float kx = 0.01f, ky = 0.09f;
            memcpy(&c[4], &kx, 4); memcpy(&c[5], &ky, 4);
            list->ResourceBarrier(1, &all);
            list->SetComputeRoot32BitConstants(2, 6, c, 0);
            list->Dispatch((gx + 7u) / 8u, (gy + 7u) / 8u, 1);
        };
        go(15u, 0u, qw, qh);
        go(21u, 0u, cw, ch);
        go(22u, (view_px != 0u ? 32768u : 0u) | (view_px << 16), cw, ch);
        go(23u, 0u, qw, qh);
        if (light) { go(18u, 0u, qw, qh); go(19u, 0u, qw, qh); go(20u, 0u, qw, qh); }
        go(16u, 0u, qw, qh);
        go(17u, light ? 1u : 0u, w, h);
    }
};
struct Hl
{
    UiPlace *place = nullptr;                // see WHERE THE HUD STANDS (null: the layer's place is the HUD's)
    Ptr<ID3D12Resource> hlo, cnt, zero, rb;
    Ptr<ID3D12Resource> uio;   // THE UI LAYER: UI colour and alpha for frame generation (R16G16B16A16_UNORM: an alpha of 16 bits)
    Ptr<ID3D12Resource> ma, mb;              // see HUD EDGES: the blocks that differ (R32_UINT, a quarter of the size each way)
    Ptr<ID3D12Resource> showt;               // a test (HostHudEdgeShow): the picture with the widened HUD tinted (rests as a copy's source)
    bool show_ok = false;
    Ptr<ID3D12DescriptorHeap> heap;
    Ptr<ID3D12RootSignature> signature;
    Ptr<ID3D12PipelineState> pso, pso_edge;
    bool edge_ok = false;
    UINT step = 0, w = 0, h = 0;
    // THE HUD REGION IN TILES: tiles in a row and all of them (0 = this frame size has more than the header's words
    // hold: not counted); the counter holds the frame's count, then one per tile.
    UINT tcols = 0, ttotal = 0;
    static const UINT kCntBytes = 16384u;   // 4 + 4 x 2048 tiles, and room
    UINT cnt_used() const { return 4u + 4u * ttotal; }
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool ok = false, comp_ok = false, measured = false;   // comp_ok: the relay's step (reads `fin` as a UAV) can run
    D3D12_CPU_DESCRIPTOR_HANDLE at(UINT i) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE c = heap->GetCPUDescriptorHandleForHeapStart();
        c.ptr += static_cast<SIZE_T>(i) * step;
        return c;
    }
    // 0..3 the frames (t0) | 4..7 the HUD-less frames (t1) | 8 hlo, 9 the counter, 10 the relay's fin (u0..u2)
    bool init(ID3D12Device *device, DXGI_FORMAT format, UINT fw, UINT fh, UINT ring, ID3D12Resource *const *frames,
              ID3D12Resource *const *hls)
    {
        w = fw; h = fh; fmt = format;
        tcols = (fw + MGPU_LINK_TILE_PX - 1u) / MGPU_LINK_TILE_PX;
        ttotal = tcols * ((fh + MGPU_LINK_TILE_PX - 1u) / MGPU_LINK_TILE_PX);
        if (ttotal > MGPU_LINK_TILE_WORDS * 32u) { tcols = 0u; ttotal = 0u; }
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = fw; td.Height = fh; td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = format; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES kRd = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, kRd, nullptr, IID_PPV_ARGS(hlo.put())))) return false;
        hlo->SetName(L"mgpu_host: the HUD-less frame");
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kCntBytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                   IID_PPV_ARGS(cnt.put())))) return false;
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES up = {};
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        if (FAILED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(zero.put())))) return false;
        void *zp = nullptr;
        if (FAILED(zero->Map(0, nullptr, &zp)) || zp == nullptr) return false;
        memset(zp, 0, kCntBytes);
        zero->Unmap(0, nullptr);
        D3D12_HEAP_PROPERTIES rbh = {};
        rbh.Type = D3D12_HEAP_TYPE_READBACK;
        if (FAILED(device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(rb.put())))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 15; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.put())))) return false;
        step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (UINT k = 0; k < 4u; ++k)
        {
            device->CreateShaderResourceView(frames[k < ring ? k : 0u], nullptr, at(k));
            device->CreateShaderResourceView(hls[k < ring ? k : 0u], nullptr, at(4u + k));
        }
        device->CreateUnorderedAccessView(hlo.get(), nullptr, nullptr, at(8));
        D3D12_UNORDERED_ACCESS_VIEW_DESC cd = {};
        cd.Format = DXGI_FORMAT_R32_TYPELESS; cd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        cd.Buffer.NumElements = kCntBytes / 4u; cd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(cnt.get(), nullptr, &cd, at(9));
        attach_fin(device, nullptr);
        {   // 11: the UI layer's output (u3)
            D3D12_RESOURCE_DESC ud = td;
            ud.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &ud, kRd, nullptr, IID_PPV_ARGS(uio.put())))) return false;
            uio->SetName(L"mgpu_host: the UI layer (colour and alpha)");
            device->CreateUnorderedAccessView(uio.get(), nullptr, nullptr, at(11));
        }
        {   // 12, 13: HUD EDGES' blocks (u4, u5); a view of nothing when they cannot be made (the step is then left out)
            D3D12_RESOURCE_DESC md = td;
            md.Width = (fw + 3u) / 4u; md.Height = (fh + 3u) / 4u; md.Format = DXGI_FORMAT_R32_UINT;
            const bool made = SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                        nullptr, IID_PPV_ARGS(ma.put()))) &&
                              SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                        nullptr, IID_PPV_ARGS(mb.put())));
            D3D12_UNORDERED_ACCESS_VIEW_DESC mv = {};
            mv.Format = DXGI_FORMAT_R32_UINT; mv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(made ? ma.get() : nullptr, nullptr, &mv, at(12));
            device->CreateUnorderedAccessView(made ? mb.get() : nullptr, nullptr, &mv, at(13));
            edge_ok = made;
            // 14: the test's picture (u6), only when asked for in the file; a view of nothing otherwise
            D3D12_UNORDERED_ACCESS_VIEW_DESC sv = {};
            sv.Format = format; sv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            show_ok = made && g_hud_edge_show &&
                      SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                                                IID_PPV_ARGS(showt.put())));
            device->CreateUnorderedAccessView(show_ok ? showt.get() : nullptr, nullptr, &sv, at(14));
            if (g_hud_edge_show)
                Log("HUD edges: TEST (HostHudEdgeShow) %s", show_ok ? "- the widened HUD is tinted magenta on the picture while it is used (DLSS 5 not shown then)"
                                                                     : "asked for, but not possible with this picture");
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
        fs.Format = format;
        comp_ok = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof o)) && o.TypedUAVLoadAdditionalFormats &&
                  SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs)) &&
                  (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
        D3D12_DESCRIPTOR_RANGE ranges[3] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors = 1; ranges[0].BaseShaderRegister = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 1;
        ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ranges[2].NumDescriptors = 7; ranges[2].BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER root[4] = {};
        for (int i = 0; i < 3; ++i)
        {
            root[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            root[i].DescriptorTable.NumDescriptorRanges = 1;
            root[i].DescriptorTable.pDescriptorRanges = &ranges[i];
        }
        root[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root[3].Constants.Num32BitValues = 6;
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 4; rd.pParameters = root;
        Ptr<ID3DBlob> blob, errors;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()))) return false;
        if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put())))) return false;
        Ptr<ID3DBlob> code, cerr;
        if (FAILED(D3DCompile(kHl, sizeof(kHl) - 1, "hudless", nullptr, nullptr, "main", "cs_5_0", 0, 0, code.put(), cerr.put())))
        {
            if (cerr.get() != nullptr) Log("the HUD-less frame: its shader did not compile: %.400s", static_cast<const char *>(cerr->GetBufferPointer()));
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = signature.get();
        pd.CS.pShaderBytecode = code->GetBufferPointer(); pd.CS.BytecodeLength = code->GetBufferSize();
        if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(pso.put())))) return false;
        if (edge_ok)
        {   // see HUD EDGES: its own shader, the same root signature; without it the step is left out
            Ptr<ID3DBlob> ecode, eerr;
            if (FAILED(D3DCompile(kHlEdge, sizeof(kHlEdge) - 1, "hudedge", nullptr, nullptr, "main", "cs_5_0", 0, 0, ecode.put(), eerr.put())))
            {
                if (eerr.get() != nullptr) Log("HUD edges: its shader did not compile: %.400s", static_cast<const char *>(eerr->GetBufferPointer()));
                edge_ok = false;
            }
            else
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC ed = pd;
                ed.CS.pShaderBytecode = ecode->GetBufferPointer(); ed.CS.BytecodeLength = ecode->GetBufferSize();
                edge_ok = SUCCEEDED(device->CreateComputePipelineState(&ed, IID_PPV_ARGS(pso_edge.put())));
            }
            if (!edge_ok) Log("HUD edges: not available (the step could not be made)");
        }
        ok = true;
        return true;
    }
    // The relay's `fin` (null: a view of nothing, for when there is no relay)
    void attach_fin(ID3D12Device *device, ID3D12Resource *fin)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC vd = {};
        vd.Format = fmt; vd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(fin, nullptr, fin != nullptr ? nullptr : &vd, at(10));
    }
    void run(ID3D12GraphicsCommandList *list, UINT k, UINT mode, UINT r = 0u, UINT gx = 0u, UINT gy = 0u, UINT c5 = ~0u)
    {
        ID3D12DescriptorHeap *heaps[] = { heap.get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(signature.get());
        list->SetPipelineState(mode >= 4u && mode != 8u ? pso_edge.get() : pso.get());
        const D3D12_GPU_DESCRIPTOR_HANDLE start = heap->GetGPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE a = start, b = start, c = start;
        a.ptr += static_cast<UINT64>(k) * step;
        b.ptr += static_cast<UINT64>(4u + k) * step;
        c.ptr += static_cast<UINT64>(8u) * step;
        list->SetComputeRootDescriptorTable(0, a);
        list->SetComputeRootDescriptorTable(1, b);
        list->SetComputeRootDescriptorTable(2, c);
        const float thr = 2.5f / 1023.0f;   // a 10-bit step and a half: the same picture copied is equal to the bit
        UINT constants[6] = { w, h, 0u, mode, c5 != ~0u ? c5 : tcols, r };
        memcpy(&constants[2], &thr, sizeof thr);
        list->SetComputeRoot32BitConstants(3, 6, constants, 0);
        if (gx == 0u) { gx = w; gy = h; }
        list->Dispatch((gx + 7) / 8, (gy + 7) / 8, 1);
    }
    // see HUD EDGES: UI colour and alpha into uio, the HUD (where set k's frame and its HUD-less frame differ) widened
    // by px pixels (rounded up to 4). Set k's two pictures readable (as after in()); uio rests readable.
    void edge(ID3D12GraphicsCommandList *list, UINT k, UINT px)
    {
        const D3D12_RESOURCE_STATES kRd = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const UINT qw = (w + 3u) / 4u, qh = (h + 3u) / 4u, r = (px + 3u) / 4u;
        D3D12_RESOURCE_BARRIER u[2] = {};
        u[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; u[0].UAV.pResource = ma.get();
        u[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; u[1].UAV.pResource = mb.get();
        const D3D12_RESOURCE_BARRIER b0 = Transition(uio.get(), kRd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b0);
        run(list, k, 4u, r, qw, qh);
        list->ResourceBarrier(2, u);
        run(list, k, 5u, r, qw, qh);
        list->ResourceBarrier(2, u);
        run(list, k, 6u, r, qw, qh);
        list->ResourceBarrier(2, u);
        if (show_ok)
        {
            const D3D12_RESOURCE_BARRIER s0 = Transition(showt.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &s0);
        }
        run(list, k, 7u, r, 0u, 0u, show_ok ? 1u : 0u);
        const D3D12_RESOURCE_BARRIER b1 = Transition(uio.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRd);
        list->ResourceBarrier(1, &b1);
        if (show_ok)
        {
            const D3D12_RESOURCE_BARRIER s1 = Transition(showt.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1, &s1);
        }
    }
    // The count the last in() left in the readback buffer (its frame is finished), as a share of the frame; -1 = none.
    double share()
    {
        if (!measured) return -1.0;
        void *p = nullptr;
        D3D12_RANGE r = { 0, 4 };
        if (FAILED(rb->Map(0, &r, &p)) || p == nullptr) return -1.0;
        unsigned n = 0;
        memcpy(&n, p, 4);
        D3D12_RANGE none = { 0, 0 };
        rb->Unmap(0, &none);
        return static_cast<double>(n) / (static_cast<double>(w) * static_cast<double>(h));
    }
    // THE HUD REGION IN TILES: the same measurement tile by tile (`out`: ttotal counts of pixels). False = none.
    bool tiles(uint32_t *out)
    {
        if (!measured || ttotal == 0u || out == nullptr) return false;
        void *p = nullptr;
        D3D12_RANGE r = { 0, cnt_used() };
        if (FAILED(rb->Map(0, &r, &p)) || p == nullptr) return false;
        memcpy(out, static_cast<const char *>(p) + 4, static_cast<size_t>(ttotal) * 4u);
        D3D12_RANGE none = { 0, 0 };
        rb->Unmap(0, &none);
        return true;
    }
    // in: set k's HUD-less frame (h<k>, COMMON -> left readable; the caller puts it back at the frame's end) into hlo,
    // counting the pixels where the frame differs; the count into the readback buffer and the counter to 0 again.
    // hlo rests readable. The frame of set k is readable (kColRead).
    void in(ID3D12GraphicsCommandList *list, UINT k, ID3D12Resource *h_k)
    {
        const D3D12_RESOURCE_STATES kRd = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        D3D12_RESOURCE_BARRIER b0[] = { Transition(h_k, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                        Transition(hlo.get(), kRd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) };
        list->ResourceBarrier(2, b0);
        run(list, k, 0u);
        D3D12_RESOURCE_BARRIER b1[] = { Transition(hlo.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRd),
                                        Transition(cnt.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE) };
        list->ResourceBarrier(2, b1);
        list->CopyBufferRegion(rb.get(), 0, cnt.get(), 0, cnt_used());
        const D3D12_RESOURCE_BARRIER b2 = Transition(cnt.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &b2);
        list->CopyBufferRegion(cnt.get(), 0, zero.get(), 0, cnt_used());
        const D3D12_RESOURCE_BARRIER b3 = Transition(cnt.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b3);
        measured = true;
    }
    // ui: THE UI LAYER of set k (h<k> COMMON -> left readable, as in) into uio, counting the pixels the HUD covers.
    void ui(ID3D12GraphicsCommandList *list, UINT k, ID3D12Resource *h_k)
    {
        const D3D12_RESOURCE_STATES kRd = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        D3D12_RESOURCE_BARRIER b0[] = { Transition(h_k, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                        Transition(uio.get(), kRd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) };
        list->ResourceBarrier(2, b0);
        if (place != nullptr) { run(list, k, 8u); place->run(list, k); }   // see WHERE THE HUD STANDS
        else run(list, k, g_ui_shadow ? 3u : 2u);   // 3: with the 2 pixels around the HUD (always, unless HostUiExact=1)
        D3D12_RESOURCE_BARRIER b1[] = { Transition(uio.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRd),
                                        Transition(cnt.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE) };
        list->ResourceBarrier(2, b1);
        list->CopyBufferRegion(rb.get(), 0, cnt.get(), 0, cnt_used());
        const D3D12_RESOURCE_BARRIER b2 = Transition(cnt.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &b2);
        list->CopyBufferRegion(cnt.get(), 0, zero.get(), 0, cnt_used());
        const D3D12_RESOURCE_BARRIER b3 = Transition(cnt.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b3);
        measured = true;
    }
    // comp (the relay; `fin` in UNORDERED_ACCESS, h<k> still readable from in): hlo = fin, fin = the frame where it has HUD.
    void comp(ID3D12GraphicsCommandList *list, UINT k)
    {
        const D3D12_RESOURCE_STATES kRd = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const D3D12_RESOURCE_BARRIER b0 = Transition(hlo.get(), kRd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b0);
        run(list, k, 1u);
        const D3D12_RESOURCE_BARRIER b1 = Transition(hlo.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRd);
        list->ResourceBarrier(1, &b1);
        // the counter took nothing in this mode; fin's writes are ordered before the caller's barrier on it
    }
};

// ---- AFTER TONE MAP (2026-12-05) ----
// The same add-on's other place in the frame, "After Tone Map" (its recommended one: DLSS 5 on the finished picture).
// What it waits for there was read out of the add-on itself (renodx-crimsondesert.addon64 of 2026-12-01; notes in the
// project, nr_ngx-hook-points). With an HDR swap chain, as here:
//   1 A draw or dispatch with one of two shaders of the game's bound - its HDR tone mapping. RenoDX knows a shader by
//     the CRC-32 of its compiled file, as it was handed to Direct3D: 0xC8F3C12C or 0xD5EB7D0B. From then, on that
//     command list and until two presents later, the add-on is waiting ("armed").
//   2 The first texture in a ResourceBarrier call on that list that goes from UNORDERED_ACCESS to a shader resource
//     and has the size of the upscaler's output: that is "the HDR picture after tone mapping" to it. It runs its
//     model on it there, in place, reading it as an HDR10 signal (ST.2084, BT.2020) whatever the texture's format.
// The "frame generation seen" line that looked like the obstacle only words its log.
// So this program gives it both:
//   1 A compute shader of its own that does nothing, compiled here, with eight bytes that mean nothing to Direct3D
//     counted through until the file's CRC-32 is 0xC8F3C12C (tm_forge.h; about a minute on a few idle-priority
//     threads, once: the file is kept as mgpu_host_tm.bin). Bound each frame, with a dispatch of no thread groups.
//     Nothing of the game's is used. RenoDX answers the way it does in the game: it builds the pipeline again with
//     its own tone mapping shader in that one's place and binds that. For that to work the root signature here names
//     what that shader uses (read from the copy in the add-on): b30 space 35, b0 space 1, t144 and t16 space 36,
//     u13 space 38, s3 space 4; RenoDX adds its own b13 space 50, as to every root signature. With no thread groups
//     none of it runs or is read.
//   2 After the stand-in (the add-on takes depth and vectors from it, and wants this frame's): the frame so far (see
//     AT THE FRAME'S SIZE: mid) as an HDR10 signal into `pq` and `pqb`, and `pq` alone in a barrier call from
//     UNORDERED_ACCESS to readable. "The size of the upscaler's output" is the size of the TEXTURE the stand-in writes
//     to, not of what it writes (read from the add-on, 2026-12-05 later), so that texture is the frame's size and so
//     are `pq` and `pqb`: After Tone Map works on the whole frame, as in the game.
// The last part (out) adds what changed between `pqb` and `pq`. Whichever place the add-on is set to, only that one's
// pair differs; nothing is chosen here.
// AFTER UPSCALER, the third place, needs no arming: the add-on runs its pass on the upscaler's output texture when
// that leaves UNORDERED_ACCESS. That texture gets the frame in linear light for it (see AT THE FRAME'S SIZE: up).
// Every other texture of the frame's size here leaves UNORDERED_ACCESS by way of COPY_SOURCE, so none of them can be
// taken for the picture after tone mapping.
// HDR10 only (with an SDR swap chain the add-on waits for the game's 8-bit display texture at its last draw instead).
const uint32_t kTmShader = 0xC8F3C12Cu;
bool g_tm = true;                // the panel's switch
int g_tm_state = 0;              // 0 not prepared yet, 1 the shader is being prepared, 2 ready, 3 not HDR, -1 not available
unsigned g_tm_tried_m = 0;       // millions of tries so far (for the panel)
void TmThreadStart() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE); }
struct Tm
{
    Ptr<ID3D12RootSignature> signature;
    Ptr<ID3D12PipelineState> pso;
    tmf::Forge forge;
    ULONGLONG started = 0;
    char form = 0;               // 'A' a part of private data added, 'B' eight letters of the compiler's name
    std::wstring file;
    // A session that ends within its first 300 frames of this (a crash is the case meant) leaves a mark; the next
    // start finds it and switches this off, so that a fault here cannot repeat at every start.
    std::wstring mark;
    bool marked = false;
    void first_frames(unsigned long long frames)
    {
        if (!marked)
        {
            marked = true;
            if (FILE *f = _wfsopen(mark.c_str(), L"wb", _SH_DENYNO)) fclose(f);
        }
        else if (frames == 300ull) DeleteFileW(mark.c_str());
    }

    bool make(ID3D12Device *device, const std::vector<uint8_t> &code, Ptr<ID3D12PipelineState> &out)
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = signature.get();
        pd.CS.pShaderBytecode = code.data();
        pd.CS.BytecodeLength = code.size();
        return SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(out.put())));
    }
    void init(ID3D12Device *device, bool is_hdr10)
    {
        if (!is_hdr10) { g_tm_state = 3; Log("After Tone Map: HDR only; this picture is SDR"); return; }
        g_tm_state = -1;
        mark = SelfFolder() + L"mgpu_host_tm.try";
        if (GetFileAttributesW(mark.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            DeleteFileW(mark.c_str());
            if (g_tm)
            {
                g_tm = false;
                CamSave(g_cam_enable);
                Log("After Tone Map: SWITCHED OFF - the last session ended within its first 300 frames with it on. The panel switches it on again.");
            }
        }
        D3D12_DESCRIPTOR_RANGE r[5] = {};
        const auto range = [&](UINT i, D3D12_DESCRIPTOR_RANGE_TYPE type, UINT reg, UINT space) {
            r[i].RangeType = type; r[i].NumDescriptors = 1; r[i].BaseShaderRegister = reg; r[i].RegisterSpace = space;
            r[i].OffsetInDescriptorsFromTableStart = i;
        };
        range(0, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 30, 35);
        range(1, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 1);
        range(2, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 144, 36);
        range(3, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16, 36);
        range(4, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 13, 38);
        D3D12_ROOT_PARAMETER root = {};
        root.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root.DescriptorTable.NumDescriptorRanges = 5;
        root.DescriptorTable.pDescriptorRanges = r;
        D3D12_STATIC_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = 1000.0f;
        sampler.ShaderRegister = 3;
        sampler.RegisterSpace = 4;
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 1;
        rd.pParameters = &root;
        rd.NumStaticSamplers = 1;
        rd.pStaticSamplers = &sampler;
        Ptr<ID3DBlob> blob, errors;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put())) ||
            FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put()))))
        {
            Log("After Tone Map: not available - the root signature could not be made");
            return;
        }
        file = SelfFolder() + L"mgpu_host_tm.bin";
        {   // kept from an earlier run
            std::vector<uint8_t> kept;
            if (FILE *f = _wfsopen(file.c_str(), L"rb", _SH_DENYNO))
            {
                uint8_t buffer[4096];
                const size_t n = fread(buffer, 1, sizeof buffer, f);
                fclose(f);
                if (n >= 64 && n < sizeof buffer) kept.assign(buffer, buffer + n);
            }
            if (!kept.empty() && tmf::Crc32(kept.data(), kept.size()) == kTmShader && tmf::DxbcOk(kept.data(), kept.size()) && make(device, kept, pso))
            {
                g_tm_state = 2;
                Log("After Tone Map: ready (the shader kept in mgpu_host_tm.bin, %u bytes, CRC-32 0x%08X); %s",
                    static_cast<unsigned>(kept.size()), kTmShader, g_tm ? "ON" : "off (the panel)");
                return;
            }
        }
        g_tm_state = 0;   // prepared by poll() once both of the panel's switches are on
    }
    void begin(ID3D12Device *device)
    {
        g_tm_state = -1;
        static const char source[] = "[numthreads(1, 1, 1)] void main() {}";
        Ptr<ID3DBlob> code, cerr;
        if (FAILED(D3DCompile(source, sizeof source - 1, "tm", nullptr, nullptr, "main", "cs_5_0", 0, 0, code.put(), cerr.put())))
        {
            Log("After Tone Map: not available - the empty shader did not compile");
            return;
        }
        const uint8_t *bytes = static_cast<const uint8_t *>(code->GetBufferPointer());
        const std::vector<uint8_t> plain(bytes, bytes + code->GetBufferSize());
        if (!tmf::DxbcOk(plain.data(), plain.size()))
        {
            Log("After Tone Map: not available - the checksum this program works out for a compiled shader (%u bytes) is not the compiler's",
                static_cast<unsigned>(plain.size()));
            return;
        }
        // Which changed form Direct3D takes is tried, not assumed.
        size_t at = 0;
        std::vector<uint8_t> changed = tmf::WithPrivatePart(plain, &at);
        if (!changed.empty())
        {
            tmf::DxbcSeal(changed);
            Ptr<ID3D12PipelineState> probe;
            if (make(device, changed, probe)) form = 'A';
        }
        if (form == 0)
        {
            changed = plain;
            at = tmf::InCompilerName(changed);
            if (at != 0)
            {
                memcpy(changed.data() + at, "mgpuhost", 8);
                tmf::DxbcSeal(changed);
                Ptr<ID3D12PipelineState> probe;
                if (make(device, changed, probe)) form = 'B';
            }
        }
        if (form == 0)
        {
            Log("After Tone Map: not available - Direct3D takes neither changed form of the empty shader (%u bytes)", static_cast<unsigned>(plain.size()));
            return;
        }
        unsigned threads = std::thread::hardware_concurrency();
        threads = threads > 4u ? threads * 3u / 4u : (threads > 1u ? threads - 1u : 1u);
        forge.on_thread = TmThreadStart;
        if (!forge.start(std::move(changed), at, kTmShader, threads)) { Log("After Tone Map: not available - the count could not start"); return; }
        started = GetTickCount64();
        g_tm_state = 1;
        Log("After Tone Map: preparing the shader the add-on knows the game's tone mapping by - once, about a minute "
            "(form %c, %u bytes, %u threads at idle priority, 4295 million tries on average)",
            form, static_cast<unsigned>(forge.file.size()), threads);
    }
    // Each frame.
    void poll(ID3D12Device *device)
    {
        if (g_tm_state == 0 && g_nr && g_tm && signature) begin(device);
        if (g_tm_state != 1) return;
        g_tm_tried_m = static_cast<unsigned>(forge.tried.load() / 1000000ull);
        if (!forge.found) return;
        forge.end();
        std::vector<uint8_t> code;
        {
            std::lock_guard<std::mutex> hold(forge.lock);
            code = forge.result;
        }
        const double seconds = static_cast<double>(GetTickCount64() - started) / 1000.0;
        if (!make(device, code, pso))
        {
            g_tm_state = -1;
            Log("After Tone Map: not available - Direct3D did not take the shader that was found (after %.0f s)", seconds);
            return;
        }
        bool kept = false;
        if (FILE *f = _wfsopen(file.c_str(), L"wb", _SH_DENYNO))
        {
            kept = fwrite(code.data(), 1, code.size(), f) == code.size();
            fclose(f);
        }
        g_tm_state = 2;
        Log("After Tone Map: ready after %.0f s and %llu million tries (CRC-32 0x%08X, %u bytes; %s); %s",
            seconds, forge.tried.load() / 1000000ull, tmf::Crc32(code.data(), code.size()), static_cast<unsigned>(code.size()),
            kept ? "kept in mgpu_host_tm.bin" : "mgpu_host_tm.bin could not be written: it is found again next time", g_tm ? "ON" : "off (the panel)");
    }
    // Step 1: the add-on is waiting from here. `table`: any place in the descriptor heap that is bound (nothing reads it).
    void arm(ID3D12GraphicsCommandList *list, D3D12_GPU_DESCRIPTOR_HANDLE table)
    {
        list->SetComputeRootSignature(signature.get());
        list->SetPipelineState(pso.get());
        list->SetComputeRootDescriptorTable(0, table);
        list->Dispatch(0, 0, 0);
    }
};

const char kOsdShader[] = R"(
Texture2D<float4> frame : register(t0);
Texture2D<float> cov : register(t1);
RWTexture2D<float4> box : register(u0);
cbuffer C : register(b0) { uint x0; uint y0; uint w; uint h; float white; float dim; uint p0; uint p1; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= w || id.y >= h) return;
  float4 c = frame.Load(int3(x0 + id.x, y0 + id.y, 0));
  float a = cov.Load(int3(id.xy, 0));
  box[id.xy] = float4(lerp(c.rgb * dim, float3(white, white, white), a), 1.0);
}
)";

// ---- SDR GAME, HDR OUT (2026-12-08) ---------------------------------------------------------------------------------
// Asked for after a day of trying to have Windows' Auto HDR on this program's picture of an SDR game (Wuthering
// Waves): Windows puts it on the game's own chain - the one nobody sees while this program shows the frames, and with
// it there the driver gives no latency report for the game - and on this program's chain under no setting tried (no
// colour space stated, an ordinary window, the per-program switch, D3DBehaviors=BufferUpgradeOverride=1 with and
// without the 10-bit word, without frame generation, without any other add-on). So the same kind of step is done
// here, on the output card: the finished SDR frame is read as gamma 2.2 light, its bright part is raised, and it is
// written as an HDR10 signal into a texture of its own, which goes to the back buffer in the frame's place. The chain
// is HDR10 then (and R10G10B10A2 whatever the game's format), frame generation works on it as with an HDR game.
//   white: what the frame's white would be without the raise, in nits. Up to a third of white (in light) nothing is
//   changed but the scale: shadows and mid tones stay as they are.
//   peak:  what the frame's white becomes. Between the third and white the light is multiplied by a factor that
//   grows with the square of the way there, from 1 to peak / white. peak = white: an SDR picture in an HDR signal.
//   The level a pixel is judged by is its luminance, pulled a third of the way to its largest channel - a saturated
//   light (a red lamp) is raised too, less than a white one - and the three channels get the same factor: the hue stays.
// Not done here, and off while this is on: the HUD-less frame and the UI layer for frame generation - they come as
// SDR pictures and would have to be changed the same way first.
const char kSdrHdr[] = R"(
Texture2D<float4> gSrc : register(t0);
RWTexture2D<float4> gDst : register(u0);
cbuffer params : register(b0) { uint w; uint h; float white; float peak; float expo; float sat; float dark; float pad1; };
float3 pq(float3 nits)
{
    float3 y = pow(saturate(nits / 10000.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= w || id.y >= h) return;
    float3 c = saturate(gSrc[id.xy].rgb);
    float3 lin = pow(c, 2.2);
    float lum = dot(lin, float3(0.2126, 0.7152, 0.0722));
    lin = max(lerp(float3(lum, lum, lum), lin, sat), 0.0);
    float top = max(lin.r, max(lin.g, lin.b));
    float level = lerp(lum, top, 0.33);
    // 2026-12-08: the raise starts at black and grows smoothly (level^expo, 1.5 as built) - a little in the middle, next to nothing
    // in the dark, all of it at white. Before, nothing under a level of 0.33 moved at all, and the user saw Game Bar's
    // slider move the dark and middle parts a little too.
    float gain = 1.0 + (max(peak, white) / white - 1.0) * pow(saturate(level), expo);
    float shade = saturate(1.0 - level / 0.18);   // 1 at black, 0 from the middle grey up
    gain *= 1.0 - dark * shade * shade;
    float3 nits = lin * white * gain;
    float3 wide = float3(dot(nits, float3(0.6274, 0.3293, 0.0433)),
                         dot(nits, float3(0.0691, 0.9195, 0.0114)),
                         dot(nits, float3(0.0164, 0.0880, 0.8956)));
    gDst[id.xy] = float4(pq(max(wide, 0.0)), 1.0);
}
)";

struct SdrHdr
{
    bool on = false;   // the chain is HDR10 and every frame goes through run()
    Ptr<ID3D12Resource> out;                 // the frame as an HDR10 signal (R10G10B10A2)
    Ptr<ID3D12DescriptorHeap> heap;          // 0..3 the shared frames, 4 the relay's finished frame, 5 out
    Ptr<ID3D12RootSignature> signature;
    Ptr<ID3D12PipelineState> pso;
    UINT step = 0, w = 0, h = 0;
    const D3D12_RESOURCE_STATES kRest = D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;   // between frames: read by the copy and by the on-screen display

    // Before the swap chain is made: the shader and its pipeline. False = nothing of this is used, the chain is as always.
    bool prepare(ID3D12Device *device)
    {
        D3D12_DESCRIPTOR_RANGE r[2] = {};
        r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 1; r[0].BaseShaderRegister = 0;
        r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 1; r[1].BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER root[3] = {};
        for (int i = 0; i < 2; ++i)
        {
            root[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            root[i].DescriptorTable.NumDescriptorRanges = 1;
            root[i].DescriptorTable.pDescriptorRanges = &r[i];
        }
        root[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root[2].Constants.Num32BitValues = 8;
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 3; rd.pParameters = root;
        Ptr<ID3DBlob> blob, errors;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()))) return false;
        if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put())))) return false;
        Ptr<ID3DBlob> code, cerr;
        if (FAILED(D3DCompile(kSdrHdr, sizeof(kSdrHdr) - 1, "sdrhdr", nullptr, nullptr, "main", "cs_5_0", 0, 0, code.put(), cerr.put())))
        {
            if (cerr.get() != nullptr) Log("SDR game, HDR out: its shader did not compile: %.400s", static_cast<const char *>(cerr->GetBufferPointer()));
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = signature.get();
        pd.CS.pShaderBytecode = code->GetBufferPointer(); pd.CS.BytecodeLength = code->GetBufferSize();
        return SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(pso.put())));
    }
    // With the shared frames open: the texture and the views. `fin`: the relay's finished frame, null = no relay.
    bool attach(ID3D12Device *device, DXGI_FORMAT frame_format, UINT fw, UINT fh, UINT ring, ID3D12Resource *const *frames, ID3D12Resource *fin)
    {
        w = fw; h = fh;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = fw; td.Height = fh; td.DepthOrArraySize = 1; td.MipLevels = 1; td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, kRest, nullptr, IID_PPV_ARGS(out.put())))) return false;
        out->SetName(L"mgpu_host: the SDR frame as an HDR10 signal");
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 6; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.put())))) return false;
        step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE c = heap->GetCPUDescriptorHandleForHeapStart(); c.ptr += static_cast<SIZE_T>(i) * step; return c; };
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = frame_format; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
        for (UINT k = 0; k < 4u; ++k) device->CreateShaderResourceView(frames[k < ring ? k : 0u], &sd, at(k));
        device->CreateShaderResourceView(fin, &sd, at(4));   // null: a view of nothing
        device->CreateUnorderedAccessView(out.get(), nullptr, nullptr, at(5));
        return true;
    }
    // `out` from the shared frame k (0..3) or from the relay's finished frame (4); both are readable by a shader now.
    void run(ID3D12GraphicsCommandList *list, UINT src, float white_nits, float peak_nits, float expo, float sat, float dark)
    {
        const D3D12_RESOURCE_BARRIER a = Transition(out.get(), kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &a);
        ID3D12DescriptorHeap *heaps[] = { heap.get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(signature.get());
        list->SetPipelineState(pso.get());
        const D3D12_GPU_DESCRIPTOR_HANDLE start = heap->GetGPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE s = start, u = start;
        s.ptr += static_cast<UINT64>(src) * step;
        u.ptr += static_cast<UINT64>(5u) * step;
        list->SetComputeRootDescriptorTable(0, s);
        list->SetComputeRootDescriptorTable(1, u);
        UINT constants[8] = { w, h, 0u, 0u, 0u, 0u, 0u, 0u };
        memcpy(&constants[2], &white_nits, sizeof white_nits);
        memcpy(&constants[3], &peak_nits, sizeof peak_nits);
        memcpy(&constants[4], &expo, sizeof expo);
        memcpy(&constants[5], &sat, sizeof sat);
        memcpy(&constants[6], &dark, sizeof dark);
        list->SetComputeRoot32BitConstants(2, 8, constants, 0);
        list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        const D3D12_RESOURCE_BARRIER b = Transition(out.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
        list->ResourceBarrier(1, &b);
    }
};

// THE HUD, FOUND BY WHAT STAYS ON THE SCREEN (2026-12-09). A game that draws its HUD straight onto the picture
// (Wuthering Waves) has neither a picture without it nor a layer of it: frame generation moves the HUD with the scene
// behind it. What the game does give is its vectors, and a HUD is the one thing on the picture that does NOT go where
// they say: with the camera turning, a HUD pixel is the same as the frame before at the SAME place, and differs from
// the frame before at the place its vector points to. The scene is the other way round. (The test itself - a vector is
// believed by what the picture shows when moved by it - is how Veyra, GPL-3.0, sorts its estimated vectors; nothing of
// its code is here, and the use is another: the game's vectors are right, the pixels they do not explain are sought.)
//   detect (every fresh frame with the game's vectors, at half size): the frame's luma is kept. A pixel that changed
//     where it is loses half its mark (a HUD pixel does not change); else, where the vector is 4 pixels or more,
//     "same here, different there" raises the mark by a tenth, and anything else (flat, unexplained) lets it sink very
//     slowly. Both directions of the vector are tried, so its sign does not matter. Marks of 0.6 and more are counted.
//   compose (the frames it is told on): UI colour and alpha as the game's own HUD layer gives them (see THE UI LAYER):
//     the frame's own colour and alpha 1 where a mark within one half-size pixel is 0.6 or more.
// Told only while the marks cover under 30 % of the picture and more than nothing, never while the game's own HUD-less
// frame or layer is in use, and not while the relay's DLSS 5 makes the frame (its HUD pixels are not this frame's).
// With SDR GAME, HDR OUT the colour is taken from the HDR10 frame, so the two go together.
const char kFindA[] = R"(
Texture2D<float4> gCol : register(t0);
Texture2D<float2> gMv : register(t1);
Texture2D<float> gPrev : register(t2);
RWTexture2D<float> gCur : register(u0);
RWTexture2D<float> gConf : register(u1);
RWByteAddressBuffer gCnt : register(u2);
SamplerState gLin : register(s0);
cbuffer params : register(b0) { uint w; uint h; uint hw; uint hh; float sx; float sy; uint flags; float thr; };
groupshared uint gs;
float luma(uint2 p)
{
    return dot(saturate(gCol.Load(int3(p, 0)).rgb), float3(0.299, 0.587, 0.114));
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0u) gs = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < hw && id.y < hh)
    {
        uint2 p = id.xy * 2u;
        uint2 q = min(p + uint2(1u, 1u), uint2(w - 1u, h - 1u));
        float l = 0.25 * (luma(p) + luma(uint2(q.x, p.y)) + luma(uint2(p.x, q.y)) + luma(q));
        gCur[id.xy] = l;
        float c = (flags & 4u) != 0u ? 0.0 : gConf[id.xy];   // 4: the first time, the marks start at nothing
        if ((flags & 2u) != 0u)
        {   // 2: the vectors lead from the frame whose luma is in gPrev
            float2 uv = (float2(id.xy) + 0.5) / float2(hw, hh);
            float2 mv = gMv.SampleLevel(gLin, uv, 0.0).xy * float2(sx, sy);   // as a fraction of the picture
            float2 px = abs(mv) * float2(w, h);
            float ds = abs(l - gPrev.Load(int3(id.xy, 0)));
            // 2026-12-09, the first run (Wuthering Waves): parts of the player's character were marked. It stands in the
            // middle of the picture while the camera goes round it, so for a few frames it too is "the same here though
            // the vector says it moved" - a quarter a frame made a mark of that in three frames, and the mark then
            // sank by a 250th a frame. What tells it from a HUD: sooner or later it CHANGES where it is, and a HUD
            // pixel never does. So a pixel that changed in place loses half at once, whatever its vector says (also
            // with the camera still), and a mark takes six frames of standing still to be made, not three.
            if (ds > 0.03) c = max(c - 0.5, 0.0);
            else if (max(px.x, px.y) >= 4.0)
            {
                float2 ua = uv + mv, ub = uv - mv;
                float da = (all(ua > 0.0) && all(ua < 1.0)) ? abs(l - gPrev.SampleLevel(gLin, ua, 0.0)) : 1.0;
                float db = (all(ub > 0.0) && all(ub < 1.0)) ? abs(l - gPrev.SampleLevel(gLin, ub, 0.0)) : 1.0;
                float dw = min(da, db);
                if (ds < 0.008 && dw > 0.03) c = min(c + 0.1, 1.0);
                else c = max(c - 0.004, 0.0);
            }
        }
        gConf[id.xy] = c;
        if (c >= thr) InterlockedAdd(gs, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0u && gs != 0u) gCnt.InterlockedAdd(0, gs);
}
)";
const char kFindB[] = R"(
Texture2D<float4> gCol : register(t0);
RWTexture2D<float4> gUi : register(u0);
RWTexture2D<float> gConf : register(u1);
cbuffer params : register(b0) { uint w; uint h; uint hw; uint hh; float sx; float sy; uint flags; float thr; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= w || id.y >= h) return;
    int2 hp = int2(id.xy >> 1);
    float m = 0.0;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    [unroll] for (int dx = -1; dx <= 1; ++dx)
    {
        int2 t = clamp(hp + int2(dx, dy), int2(0, 0), int2(int(hw) - 1, int(hh) - 1));
        m = max(m, gConf[uint2(t)]);
    }
    float a = m >= thr ? 1.0 : 0.0;
    float3 c = gCol.Load(int3(id.xy, 0)).rgb;
    if ((flags & 16u) != 0u)
    {   // 16: a test (HostHudFindShow) - the picture itself with the found HUD tinted magenta; sx = how bright
        gUi[id.xy] = float4(lerp(c, float3(sx, 0.0, sx), a * 0.6), 1.0);
        return;
    }
    gUi[id.xy] = float4(c * a, a);
}
)";
struct HudFind
{
    bool ok = false;
    Ptr<ID3D12Resource> lum[2];              // the frame's luma at half size: this frame's and the one before (they swap)
    Ptr<ID3D12Resource> conf;                // the marks (R32_FLOAT: read and written in place)
    Ptr<ID3D12Resource> uio;                 // UI colour and alpha for frame generation (R16G16B16A16_UNORM, the frame's size)
    Ptr<ID3D12Resource> show;                // a test (HostHudFindShow): the picture with the found HUD tinted, for the back buffer
    Ptr<ID3D12Resource> cnt, zero, rb;       // the count of marked pixels, a zero to put it back, and where it is read
    Ptr<ID3D12DescriptorHeap> heap;          // 0..3 the frames | 4 the vectors | 5,6 lum (read) | 7,8 lum (written) | 9 conf | 10 cnt | 11 uio | 12 the HDR10 frame | 13 show
    Ptr<ID3D12RootSignature> signature;
    Ptr<ID3D12PipelineState> pso_a, pso_b;
    UINT step = 0, w = 0, h = 0, hw = 0, hh = 0, flip = 0;
    bool have_prev = false, measured = false, first = true;
    const D3D12_RESOURCE_STATES kRd = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const float kThr = 0.6f;
    D3D12_CPU_DESCRIPTOR_HANDLE at(UINT i) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE c = heap->GetCPUDescriptorHandleForHeapStart();
        c.ptr += static_cast<SIZE_T>(i) * step;
        return c;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gat(UINT i) const
    {
        D3D12_GPU_DESCRIPTOR_HANDLE g = heap->GetGPUDescriptorHandleForHeapStart();
        g.ptr += static_cast<UINT64>(i) * step;
        return g;
    }
    bool compile(ID3D12Device *device, const char *text, size_t bytes, const char *name, ID3D12PipelineState **out)
    {
        Ptr<ID3DBlob> code, cerr;
        if (FAILED(D3DCompile(text, bytes, name, nullptr, nullptr, "main", "cs_5_0", 0, 0, code.put(), cerr.put())))
        {
            if (cerr.get() != nullptr) Log("the HUD found by what stays on the screen: shader %s did not compile: %.400s", name, static_cast<const char *>(cerr->GetBufferPointer()));
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = signature.get();
        pd.CS.pShaderBytecode = code->GetBufferPointer(); pd.CS.BytecodeLength = code->GetBufferSize();
        return SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(out)));
    }
    // `motion`: this program's own copy of the game's vectors (readable between frames). `hdr_out`: SDR GAME, HDR OUT's
    // frame, or null.
    // show_fmt: the back buffer's format when the test picture is wanted (R10G10B10A2 or R8G8B8A8), else UNKNOWN.
    bool init(ID3D12Device *device, UINT fw, UINT fh, UINT ring, ID3D12Resource *const *frames, ID3D12Resource *motion, ID3D12Resource *hdr_out,
              DXGI_FORMAT show_fmt)
    {
        if (motion == nullptr || fw < 16u || fh < 16u) return false;
        w = fw; h = fh; hw = (fw + 1u) / 2u; hh = (fh + 1u) / 2u;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = hw; td.Height = hh; td.DepthOrArraySize = 1; td.MipLevels = 1; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        td.Format = DXGI_FORMAT_R16_FLOAT;
        for (int i = 0; i < 2; ++i)
        {
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, kRd, nullptr, IID_PPV_ARGS(lum[i].put())))) return false;
            lum[i]->SetName(L"mgpu_host: the frame's luma at half size (the HUD found by what stays)");
        }
        td.Format = DXGI_FORMAT_R32_FLOAT;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(conf.put())))) return false;
        conf->SetName(L"mgpu_host: the marks of what stays on the screen");
        td.Width = w; td.Height = h; td.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, kRd, nullptr, IID_PPV_ARGS(uio.put())))) return false;
        uio->SetName(L"mgpu_host: the found HUD (colour and alpha)");
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 16; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(cnt.put())))) return false;
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES up = {};
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        if (FAILED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(zero.put())))) return false;
        void *zp = nullptr;
        if (FAILED(zero->Map(0, nullptr, &zp)) || zp == nullptr) return false;
        memset(zp, 0, 16);
        zero->Unmap(0, nullptr);
        D3D12_HEAP_PROPERTIES rbh = {};
        rbh.Type = D3D12_HEAP_TYPE_READBACK;
        if (FAILED(device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rb.put())))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 14; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.put())))) return false;
        step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (show_fmt == DXGI_FORMAT_R10G10B10A2_UNORM || show_fmt == DXGI_FORMAT_R8G8B8A8_UNORM)
        {   // the test picture: not a reason to fail when it cannot be made
            td.Format = show_fmt;
            if (SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(show.put()))))
            {
                show->SetName(L"mgpu_host: the picture with the found HUD tinted (a test)");
                device->CreateUnorderedAccessView(show.get(), nullptr, nullptr, at(13));
            }
        }
        for (UINT k = 0; k < 4u; ++k) device->CreateShaderResourceView(frames[k < ring ? k : 0u], nullptr, at(k));
        device->CreateShaderResourceView(motion, nullptr, at(4));
        for (UINT i = 0; i < 2u; ++i)
        {
            device->CreateShaderResourceView(lum[i].get(), nullptr, at(5u + i));
            device->CreateUnorderedAccessView(lum[i].get(), nullptr, nullptr, at(7u + i));
        }
        device->CreateUnorderedAccessView(conf.get(), nullptr, nullptr, at(9));
        D3D12_UNORDERED_ACCESS_VIEW_DESC cd = {};
        cd.Format = DXGI_FORMAT_R32_TYPELESS; cd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        cd.Buffer.NumElements = 4u; cd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(cnt.get(), nullptr, &cd, at(10));
        device->CreateUnorderedAccessView(uio.get(), nullptr, nullptr, at(11));
        D3D12_SHADER_RESOURCE_VIEW_DESC nd = {};   // null: a view of nothing
        nd.Format = DXGI_FORMAT_R10G10B10A2_UNORM; nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; nd.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(hdr_out, hdr_out != nullptr ? nullptr : &nd, at(12));
        D3D12_DESCRIPTOR_RANGE r[6] = {};
        for (UINT i = 0; i < 6u; ++i)
        {
            r[i].RangeType = i < 3u ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            r[i].NumDescriptors = 1; r[i].BaseShaderRegister = i < 3u ? i : i - 3u;
        }
        D3D12_ROOT_PARAMETER root[7] = {};
        for (UINT i = 0; i < 6u; ++i)
        {
            root[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            root[i].DescriptorTable.NumDescriptorRanges = 1;
            root[i].DescriptorTable.pDescriptorRanges = &r[i];
        }
        root[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root[6].Constants.Num32BitValues = 8;
        D3D12_STATIC_SAMPLER_DESC ss = {};
        ss.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        ss.MaxLOD = D3D12_FLOAT32_MAX;
        ss.ShaderRegister = 0; ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 7; rd.pParameters = root;
        rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
        Ptr<ID3DBlob> blob, errors;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()))) return false;
        if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put())))) return false;
        if (!compile(device, kFindA, sizeof(kFindA) - 1, "hudfind_detect", pso_a.put())) return false;
        if (!compile(device, kFindB, sizeof(kFindB) - 1, "hudfind_compose", pso_b.put())) return false;
        ok = true;
        return true;
    }
    void bind(ID3D12GraphicsCommandList *list, ID3D12PipelineState *pso, UINT src, UINT prev, UINT out, float sx, float sy, UINT flags)
    {
        ID3D12DescriptorHeap *heaps[] = { heap.get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(signature.get());
        list->SetPipelineState(pso);
        list->SetComputeRootDescriptorTable(0, gat(src));
        list->SetComputeRootDescriptorTable(1, gat(4));
        list->SetComputeRootDescriptorTable(2, gat(prev));
        list->SetComputeRootDescriptorTable(3, gat(out));
        list->SetComputeRootDescriptorTable(4, gat(9));
        list->SetComputeRootDescriptorTable(5, gat(10));
        UINT constants[8] = { w, h, hw, hh, 0u, 0u, flags, 0u };
        memcpy(&constants[4], &sx, sizeof sx);
        memcpy(&constants[5], &sy, sizeof sy);
        memcpy(&constants[7], &kThr, sizeof kThr);
        list->SetComputeRoot32BitConstants(6, 8, constants, 0);
    }
    // The share of the picture the marks covered when detect last ran (its frame is finished); -1 = none yet.
    double share()
    {
        if (!measured) return -1.0;
        void *p = nullptr;
        D3D12_RANGE r = { 0, 4 };
        if (FAILED(rb->Map(0, &r, &p)) || p == nullptr) return -1.0;
        unsigned n = 0;
        memcpy(&n, p, 4);
        D3D12_RANGE none = { 0, 0 };
        rb->Unmap(0, &none);
        return static_cast<double>(n) / (static_cast<double>(hw) * static_cast<double>(hh));
    }
    // detect: set k's frame (readable) and this program's vectors (readable). sx, sy: a vector times these is a
    // fraction of the picture. judge: the vectors lead from the frame detect saw last.
    void detect(ID3D12GraphicsCommandList *list, UINT k, float sx, float sy, bool judge)
    {
        const UINT cur = flip, prev = flip ^ 1u;
        const D3D12_RESOURCE_BARRIER b0 = Transition(lum[cur].get(), kRd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b0);
        bind(list, pso_a.get(), k, 5u + prev, 7u + cur, sx, sy, (judge && have_prev ? 2u : 0u) | (first ? 4u : 0u));
        list->Dispatch((hw + 7) / 8, (hh + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER b1[3] = { Transition(lum[cur].get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRd),
                                         Transition(cnt.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE), {} };
        b1[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;   // the marks are read by compose after this
        b1[2].UAV.pResource = conf.get();
        list->ResourceBarrier(3, b1);
        list->CopyBufferRegion(rb.get(), 0, cnt.get(), 0, 4);
        const D3D12_RESOURCE_BARRIER b2 = Transition(cnt.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &b2);
        list->CopyBufferRegion(cnt.get(), 0, zero.get(), 0, 4);
        const D3D12_RESOURCE_BARRIER b3 = Transition(cnt.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b3);
        flip ^= 1u; have_prev = true; measured = true; first = false;
    }
    // compose: `uio` from the marks and the colour of heap entry src (a frame 0..3, or 12 the HDR10 frame; readable).
    void compose(ID3D12GraphicsCommandList *list, UINT src)
    {
        const D3D12_RESOURCE_BARRIER b0 = Transition(uio.get(), kRd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b0);
        bind(list, pso_b.get(), src, 5u, 11u, 0.0f, 0.0f, 0u);
        list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        const D3D12_RESOURCE_BARRIER b1 = Transition(uio.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRd);
        list->ResourceBarrier(1, &b1);
    }
    // Switched off in the panel: everything is given back (some 80 MiB at 4K); init makes it again. Only when nothing
    // of it is in a command list still running (the caller waits a few hundred frames after its last use).
    void release()
    {
        lum[0].put(); lum[1].put(); conf.put(); uio.put(); show.put(); cnt.put(); zero.put(); rb.put();
        heap.put(); signature.put(); pso_a.put(); pso_b.put();
        ok = false; have_prev = false; measured = false; first = true; flip = 0;
    }
    // A test (HostHudFindShow): `show` = the same colour with the found HUD tinted (level: the tint's brightness in the
    // picture's own terms); it rests as a copy's source, for the back buffer.
    void compose_show(ID3D12GraphicsCommandList *list, UINT src, float level)
    {
        const D3D12_RESOURCE_BARRIER b0 = Transition(show.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &b0);
        bind(list, pso_b.get(), src, 5u, 13u, level, 0.0f, 16u);
        list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        const D3D12_RESOURCE_BARRIER b1 = Transition(show.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &b1);
    }
};
struct Osd
{
    static const UINT W = 768, H = 160;
    bool ok = false, dirty = false, tried = false, blend = false;
    unsigned scale_now = 0;
    UINT used_w = 0, used_h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    unsigned white = 235;                 // the text's code value: 8-bit, or 10-bit for RGB10A2
    float white_f = 0.92f;                // the same, 0..1
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HFONT font = nullptr;
    void *bits = nullptr;
    Ptr<ID3D12Resource> tex, upload, box;   // tex: the text (coverage R8 with the blend, else the opaque box itself)
    Ptr<ID3D12DescriptorHeap> heap;         // 0..3 the shared frames, 4 the coverage, 5 the blended box
    Ptr<ID3D12RootSignature> signature;
    Ptr<ID3D12PipelineState> pso;
    UINT step = 0;
    BYTE *mapped = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COPY_SOURCE;

    // The blend pass's objects. False = none of it is used.
    bool init_blend(ID3D12Device *device, DXGI_FORMAT format, UINT ring, ID3D12Resource *const *frames)
    {
        if (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R10G10B10A2_UNORM) return false;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        bd.Width = W;
        bd.Height = H;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = format;
        bd.SampleDesc.Count = 1;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                                   IID_PPV_ARGS(box.put())))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 6;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.put())))) return false;
        step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(i) * step; return h; };
        for (UINT k = 0; k < ring && k < 4u; ++k) device->CreateShaderResourceView(frames[k], nullptr, at(k));
        device->CreateUnorderedAccessView(box.get(), nullptr, nullptr, at(5));
        D3D12_DESCRIPTOR_RANGE ranges[3] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors = 1; ranges[0].BaseShaderRegister = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 1;
        ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ranges[2].NumDescriptors = 1; ranges[2].BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER root[4] = {};
        for (int i = 0; i < 3; ++i)
        {
            root[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            root[i].DescriptorTable.NumDescriptorRanges = 1;
            root[i].DescriptorTable.pDescriptorRanges = &ranges[i];
        }
        root[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root[3].Constants.Num32BitValues = 8;
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 4;
        rd.pParameters = root;
        Ptr<ID3DBlob> blob, errors, code, cerr;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()))) return false;
        if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put())))) return false;
        if (FAILED(D3DCompile(kOsdShader, sizeof(kOsdShader) - 1, "osd", nullptr, nullptr, "main", "cs_5_0", 0, 0, code.put(), cerr.put()))) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = signature.get();
        pd.CS.pShaderBytecode = code->GetBufferPointer();
        pd.CS.BytecodeLength = code->GetBufferSize();
        if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(pso.put())))) return false;
        return true;
    }

    bool init(ID3D12Device *device, DXGI_FORMAT format, bool hdr10, unsigned scale10, UINT ring, ID3D12Resource *const *frames)
    {
        if (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_R10G10B10A2_UNORM)
            return false;
        fmt = format;
        // HDR10: about 200 nits (ST.2084 code 0.58), not the signal's peak
        white = (format == DXGI_FORMAT_R10G10B10A2_UNORM) ? (hdr10 ? 593u : 940u) : 235u;
        white_f = (format == DXGI_FORMAT_R10G10B10A2_UNORM) ? static_cast<float>(white) / 1023.f : static_cast<float>(white) / 255.f;
        dc = CreateCompatibleDC(nullptr);
        if (dc == nullptr) return false;
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = static_cast<LONG>(W);
        bi.bmiHeader.biHeight = -static_cast<LONG>(H);   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp == nullptr || bits == nullptr) return false;
        SelectObject(dc, bmp);
        set_scale(scale10);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));

        blend = init_blend(device, format, ring, frames);
        rest = blend ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_HEAP_PROPERTIES heap_props = {};
        heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = W;
        desc.Height = H;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = blend ? DXGI_FORMAT_R8_UNORM : format;
        desc.SampleDesc.Count = 1;
        if (FAILED(device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &desc, rest, nullptr, IID_PPV_ARGS(tex.put())))) return false;
        if (blend)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<SIZE_T>(4) * step;
            device->CreateShaderResourceView(tex.get(), nullptr, h);
        }
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
        D3D12_HEAP_PROPERTIES up = {};
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buf = {};
        buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width = bytes;
        buf.Height = 1;
        buf.DepthOrArraySize = 1;
        buf.MipLevels = 1;
        buf.SampleDesc.Count = 1;
        buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(upload.put())))) return false;
        void *m = nullptr;
        if (FAILED(upload->Map(0, nullptr, &m)) || m == nullptr) return false;
        mapped = static_cast<BYTE *>(m);
        ok = true;
        return true;
    }

    // The text's size: 26 px at scale 1.0 (the add-on's OsdScale / 10), as the add-on's own display had it.
    void set_scale(unsigned scale10)
    {
        if (dc == nullptr || scale10 == scale_now) return;
        scale_now = scale10;
        int px = static_cast<int>(26u * scale10 / 10u);
        if (px < 8) px = 8;
        if (px > 72) px = 72;
        HFONT f = CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        if (f == nullptr) return;
        SelectObject(dc, f);
        if (font != nullptr) DeleteObject(font);
        font = f;
    }

    // New text (a few lines). Called a couple of times a second, between frames (the GPU is idle on the upload buffer).
    void set_text(const wchar_t *text)
    {
        if (!ok) return;
        if (text == nullptr || text[0] == 0) { used_w = 0; used_h = 0; return; }   // every switch off: nothing is drawn
        const int pad = 10;
        memset(bits, 0, static_cast<size_t>(W) * H * 4u);
        RECT calc = { pad, pad, static_cast<LONG>(W) - pad, static_cast<LONG>(H) - pad };
        DrawTextW(dc, text, -1, &calc, DT_CALCRECT | DT_NOPREFIX | DT_LEFT | DT_TOP);
        RECT draw = { pad, pad, static_cast<LONG>(W) - pad, static_cast<LONG>(H) - pad };
        DrawTextW(dc, text, -1, &draw, DT_NOPREFIX | DT_LEFT | DT_TOP);
        GdiFlush();
        used_w = static_cast<UINT>(calc.right + pad) < W ? static_cast<UINT>(calc.right + pad) : W;
        used_h = static_cast<UINT>(calc.bottom + pad) < H ? static_cast<UINT>(calc.bottom + pad) : H;
        const BYTE *src = static_cast<const BYTE *>(bits);
        for (UINT y = 0; y < H; ++y)
        {
            const BYTE *in = src + static_cast<size_t>(y) * W * 4u;
            BYTE *out = mapped + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch;
            for (UINT x = 0; x < W; ++x)
            {
                const unsigned a = in[x * 4u + 1u];              // GDI's grey coverage (the green byte)
                if (blend) { out[x] = static_cast<BYTE>(a); continue; }
                const unsigned v = a * white / 255u;
                if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM)
                {
                    const UINT32 packed = v | (v << 10) | (v << 20) | (3u << 30);
                    memcpy(out + x * 4u, &packed, 4);
                }
                else { out[x * 4u] = static_cast<BYTE>(v); out[x * 4u + 1u] = static_cast<BYTE>(v); out[x * 4u + 2u] = static_cast<BYTE>(v); out[x * 4u + 3u] = 255; }
            }
        }
        dirty = true;
    }

    // On the frame's list, while the back buffer is in COPY_DEST and the shared frame k is readable by a shader.
    void record(ID3D12GraphicsCommandList *list, ID3D12Resource *backbuffer, UINT bw, UINT bh, unsigned corner, UINT k)
    {
        if (!ok || used_w == 0 || used_h == 0 || used_w + 24u > bw || used_h + 24u > bh) return;
        if (dirty)
        {
            const D3D12_RESOURCE_BARRIER a = Transition(tex.get(), rest, D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1, &a);
            D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
            dst.pResource = tex.get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = upload.get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = fp;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            const D3D12_RESOURCE_BARRIER b = Transition(tex.get(), D3D12_RESOURCE_STATE_COPY_DEST, rest);
            list->ResourceBarrier(1, &b);
            dirty = false;
        }
        const UINT m = 12;
        const UINT x = (corner & 1u) ? bw - used_w - m : m, y = (corner & 2u) ? bh - used_h - m : m;
        D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
        dst.pResource = backbuffer;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX area = { 0, 0, 0, used_w, used_h, 1 };
        if (!blend)
        {
            src.pResource = tex.get();
            list->CopyTextureRegion(&dst, x, y, 0, &src, &area);
            return;
        }
        // the frame's own pixels under the display, darkened, with the text over them
        const D3D12_RESOURCE_BARRIER to_uav = Transition(box.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &to_uav);
        ID3D12DescriptorHeap *heaps[] = { heap.get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(signature.get());
        list->SetPipelineState(pso.get());
        const auto at = [&](UINT i) { D3D12_GPU_DESCRIPTOR_HANDLE h = heap->GetGPUDescriptorHandleForHeapStart(); h.ptr += static_cast<UINT64>(i) * step; return h; };
        list->SetComputeRootDescriptorTable(0, at(k < 4u ? k : 0u));
        list->SetComputeRootDescriptorTable(1, at(4));
        list->SetComputeRootDescriptorTable(2, at(5));
        struct { UINT x0, y0, w, h; float white, dim; UINT p0, p1; } c = { x, y, used_w, used_h, white_f, 0.55f, 0u, 0u };
        list->SetComputeRoot32BitConstants(3, 8, &c, 0);
        list->Dispatch((used_w + 7u) / 8u, (used_h + 7u) / 8u, 1);
        const D3D12_RESOURCE_BARRIER to_src = Transition(box.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &to_src);
        src.pResource = box.get();
        list->CopyTextureRegion(&dst, x, y, 0, &src, &area);
    }
};

}  // namespace

int main(int argc, char **argv)
{
    unsigned long game_pid = 0, gen = 0;
    bool fake_focus = true, click_through = true;
    int standin = 1;               // 0 none, 1 native (the depth's size in and out), 2 full (the depth's size -> the frame's)
    double seconds = 0.0;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        if (a == "--link" && i + 2 < argc) { game_pid = strtoul(argv[++i], nullptr, 10); gen = strtoul(argv[++i], nullptr, 10); }
        else if (a == "--no-fake-focus") fake_focus = false;
        else if (a == "--no-click-through") click_through = false;
        else if (a == "--standin" && i + 1 < argc) { const std::string v = argv[++i]; standin = v == "none" ? 0 : (v == "full" ? 2 : 1); }
        else if (a == "--seconds" && i + 1 < argc) seconds = atof(argv[++i]);
    }
    {   // the real pixel size of the display, not the scaled one
        using Fn = BOOL(WINAPI *)(HANDLE);
        HMODULE u = GetModuleHandleW(L"user32.dll");
        const Fn set = u ? reinterpret_cast<Fn>(GetProcAddress(u, "SetProcessDpiAwarenessContext")) : nullptr;
        if (set) set(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));   // PER_MONITOR_AWARE_V2
    }
    const std::wstring folder = SelfFolder();
    {
        const std::wstring lp = folder + L"mgpu_host.log";
        g_log = _wfsopen(lp.c_str(), L"w", _SH_DENYNO);   // readable while this program runs
    }
    Log("mgpu_host: link to game pid %lu, arm %lu%s, stand-in %s", game_pid, gen, fake_focus ? "" : ", NO fake focus",
        standin == 0 ? "none" : (standin == 2 ? "full" : "native"));
    if (game_pid == 0) Fail("started without --link <game pid> <arm number>: this program is started by the MGPU Link add-on");
    // Before anything here makes ReShade's add-ons load Streamline: its slSetConstants entry is taken as it is mapped.
    g_cam_wanted = g_cam_enable = CamLoad();
    if (g_cam_wanted || g_hl_enable || IniGet(L"HostSlLog", 0) == 0) CamSetUp();   // the camera's entry, and the tags' (see THE HUD-LESS FRAME)
    Log("the game's camera for frame generation: %s", !g_cam_wanted ? "switched off (mgpu.ini HostCamera, the panel's switch): nothing is set up" :
        g_cam_state == 1 ? "asked to be told when Streamline (sl.interposer.dll) is loaded on this side" :
        g_cam_state == 2 ? "sl.interposer.dll was loaded already; its slSetConstants entry is replaced, but whoever loaded it may hold the old one" :
                           "could NOT be set up (see the camera line below)");
    // ReShade is this program's dxgi.dll. Registered with it, this program hears of its runtime and of its overlay.
    const bool reshade_ok = reshade::register_addon(GetModuleHandleW(nullptr));
    if (reshade_ok)
    {
        reshade::register_event<reshade::addon_event::init_effect_runtime>(OnInitRuntime);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(OnDestroyRuntime);
        reshade::register_event<reshade::addon_event::reshade_open_overlay>(OnOpenOverlay);
        reshade::register_overlay("MGPU Link", DrawLinkTab);
    }
    Log("ReShade: %s", reshade_ok ? "this program is registered with it (the panel: Home)"
                                  : "NOT there or it refused the registration: no panel on the output side");

    // ---- the shared header ----
    wchar_t name[96];
    const auto name_of = [&](const wchar_t *what, int k) {
        if (k >= 0) _snwprintf_s(name, 96, _TRUNCATE, L"Local\\MgpuLink_%lu_%lu_%ls%d", game_pid, gen, what, k);
        else        _snwprintf_s(name, 96, _TRUNCATE, L"Local\\MgpuLink_%lu_%lu_%ls", game_pid, gen, what);
        return name;
    };
    HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name_of(L"hdr", -1));
    if (map == nullptr) Fail("the shared header is not there (the add-on makes it before it starts this program)", static_cast<long>(GetLastError()));
    mgpu_link_header *hdr = static_cast<mgpu_link_header *>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(mgpu_link_header)));
    if (hdr == nullptr) Fail("the shared header could not be mapped", static_cast<long>(GetLastError()));
    if (hdr->magic != MGPU_LINK_MAGIC || hdr->version != MGPU_LINK_VERSION || hdr->bytes != sizeof(mgpu_link_header))
        Fail("the shared header is not this program's version (add-on and mgpu_host.exe are from different builds)", static_cast<long>(hdr->version));
    g_hdr = hdr;
    hdr->host_pid = GetCurrentProcessId();
    HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, name_of(L"ev", -1));
    if (ev == nullptr) Fail("the frame event is not there", static_cast<long>(GetLastError()));
    HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, game_pid);
    if (game == nullptr) Log("the game's process could not be opened for watching (error %lu): this program then ends only when told to", GetLastError());

    const UINT width = hdr->width, height = hdr->height;
    const DXGI_FORMAT color_fmt = static_cast<DXGI_FORMAT>(hdr->color_fmt);
    const bool have_depth = hdr->depth_fmt != 0, have_mvec = hdr->mvec_fmt != 0;
    const UINT ring = hdr->ring;
    Log("frame %ux%u format %u, colour space code %d | depth %ux%u format %u %s | vectors %ux%u format %u | %u sets, shared texture flags choice %u",
        width, height, hdr->color_fmt, static_cast<int>(hdr->color_space), hdr->depth_w, hdr->depth_h, hdr->depth_fmt,
        hdr->depth_inverted ? "inverted" : "normal", hdr->mvec_w, hdr->mvec_h, hdr->mvec_fmt, ring, hdr->shared_flags);
    if (ring == 0 || ring > 4 || width == 0 || height == 0) Fail("the shared header's values make no sense");
    if (color_fmt != DXGI_FORMAT_R8G8B8A8_UNORM && color_fmt != DXGI_FORMAT_B8G8R8A8_UNORM &&
        color_fmt != DXGI_FORMAT_R10G10B10A2_UNORM && color_fmt != DXGI_FORMAT_R16G16B16A16_FLOAT)
        Fail("the frame's format cannot be a swap chain's (only RGBA8, BGRA8, RGB10A2 and RGBA16F can)", static_cast<long>(hdr->color_fmt));

    // ---- the neural card: the adapter the shared textures live on ----
    Ptr<IDXGIFactory4> factory;
    Check(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())), "factory");
    Ptr<IDXGIAdapter1> adapter;
    RECT screen = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    bool display_hdr = false;
    float display_peak = 0.0f;
    for (UINT i = 0;; ++i)
    {
        Ptr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, a.put()) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d = {};
        a->GetDesc1(&d);
        if (d.AdapterLuid.LowPart != hdr->adapter_luid_low || d.AdapterLuid.HighPart != hdr->adapter_luid_high) continue;
        Ptr<IDXGIOutput> o;
        if (a->EnumOutputs(0, o.put()) != DXGI_ERROR_NOT_FOUND)
        {
            DXGI_OUTPUT_DESC od = {};
            if (SUCCEEDED(o->GetDesc(&od))) { screen = od.DesktopCoordinates; lstrcpynW(g_sdrhdr_gdi, od.DeviceName, 32); }
            Ptr<IDXGIOutput6> o6;   // SDR GAME, HDR OUT: is the display in HDR, and what does it say its peak is
            DXGI_OUTPUT_DESC1 od1 = {};
            if (SUCCEEDED(o->QueryInterface(IID_PPV_ARGS(o6.put()))) && SUCCEEDED(o6->GetDesc1(&od1)))
            {
                display_hdr = od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                display_peak = od1.MaxLuminance;
            }
        }
        Log("adapter: %ls, its first display at (%ld,%ld) %ldx%ld", d.Description, screen.left, screen.top,
            screen.right - screen.left, screen.bottom - screen.top);
        adapter.p = a.p;
        a.p = nullptr;
        break;
    }
    if (!adapter) Fail("the adapter the add-on named was not found");

    // ---- the window: never focused, above the game's, and nothing of the mouse stops at it ----
    // The styles are the ones the bridge's own picture window had on this machine (its OverlayWindow=3): layered and
    // transparent to the mouse, so a click and the pointer itself go to the game's window underneath, which stays the
    // foreground window and keeps keyboard, mouse and pad. An ordinary window swap chain on it was the form the
    // display's variable refresh followed.
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"MgpuHost";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    // A TEST (2026-12-08): HostTestWindow=1 in mgpu.ini - the window a quarter of the display, at its top left, the
    // picture scaled into it (the swap chain keeps the frame's size). The game's own picture stays visible around it,
    // so the two can be compared at once: asked for while looking for Windows' Auto HDR on this program's picture.
    // And it is an ordinary window then - a click on it brings it to the front, so that the Xbox Game Bar (Win+G)
    // takes THIS program as the game in front and its HDR intensity slider works on this picture.
    // HostTestWindow=2: the window as it always is (as large as the display, the mouse passes through, never in
    // front) - until Home is pressed: then it comes to the front, as an ordinary window, and Home again gives the
    // front back to the game. So the game can be played up to the place the Game Bar's slider is to be tried at.
    // (No panel in this mode: Home is taken for this.)
    const int test_mode = IniGet(L"HostTestWindow", 0);
    const bool test_window = test_mode != 0;
    g_sdrhdr_tune_show = test_window;
    if (test_mode == 1) { click_through = false; g_test_front = true; }
    DWORD ex_style = test_mode == 1 ? WS_EX_TOPMOST : (WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW);
    if (click_through) ex_style |= WS_EX_LAYERED | WS_EX_TRANSPARENT;
    const int win_w = (screen.right - screen.left) / (test_mode == 1 ? 2 : 1), win_h = (screen.bottom - screen.top) / (test_mode == 1 ? 2 : 1);
    g_window = CreateWindowExW(ex_style, wc.lpszClassName, L"MGPU Link output", WS_POPUP,
                               screen.left, screen.top, win_w, win_h,
                               nullptr, nullptr, wc.hInstance, nullptr);
    if (test_window) Log("window: HostTestWindow=%d - %s (%dx%d) (a test)", test_mode,
                         test_mode == 1 ? "a quarter of the display at its top left, the picture scaled into it; a click brings it to the front"
                                        : "as always, until Home brings it to the front (Home again: the game is in front again)",
                         win_w, win_h);
    if (g_window == nullptr) Fail("window", static_cast<long>(GetLastError()));
    if (click_through) SetLayeredWindowAttributes(g_window, 0, 255, LWA_ALPHA);
    Log("window: %s", click_through ? "the mouse passes through to the game" : "NOT click-through (--no-click-through)");
    KeysListen();
    bool visible = false;   // shown with the first frame, hidden again when no frame has come for a while

    Ptr<ID3D12Device> device;
    Check(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())), "device");
    D3D12_COMMAND_QUEUE_DESC queue_desc = {};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Ptr<ID3D12CommandQueue> queue;
    Check(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue.put())), "queue");

    // SDR GAME, HDR OUT: decided here, before the chain is made
    SdrHdr sdrhdr;
    g_sdrhdr_display_peak = display_peak > 0.0f ? static_cast<unsigned>(display_peak + 0.5f) : 0u;
    g_sdrhdr_state = 0;
    if (g_sdrhdr_want)
    {
        if (hdr->color_space != 1u) g_sdrhdr_state = 2;
        else if (!display_hdr) g_sdrhdr_state = 3;
        else if (!sdrhdr.prepare(device.get())) g_sdrhdr_state = 4;
        else { sdrhdr.on = true; g_sdrhdr_state = 1; }
        if (sdrhdr.on)
        {
            const int n = ReadSdrWhite();
            if (n > 0) InterlockedExchange(&g_sdrhdr_win_white, n);
            Log("SDR game, HDR out: the picture's white is %d nits (%s)", n > 0 ? n : 200,
                n > 0 ? "Windows' SDR content brightness for this display, followed as it is moved" : "Windows' own could NOT be read: 200 is used");
            const HANDLE wt = CreateThread(nullptr, 0, SdrWhiteThread, nullptr, 0, nullptr);
            if (wt != nullptr) CloseHandle(wt);
        }
        Log("SDR game, HDR out: %s (the display: %s, peak %.0f nits as it says)",
            g_sdrhdr_state == 1 ? "ON - the SDR frame goes out as an HDR10 signal, its bright part raised"
            : g_sdrhdr_state == 2 ? "not for this game: its picture is not an sRGB one"
            : g_sdrhdr_state == 3 ? "not now: the display is not in HDR (Windows' HDR switch)" : "could NOT be set up: off",
            display_hdr ? "HDR" : "SDR", display_peak);
    }
    DXGI_SWAP_CHAIN_DESC1 sc = {};
    sc.Width = width;
    sc.Height = height;
    sc.Format = sdrhdr.on ? DXGI_FORMAT_R10G10B10A2_UNORM : color_fmt;
    sc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount = 3;
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    Ptr<IDXGISwapChain1> swapchain1;
    Check(factory->CreateSwapChainForHwnd(queue.get(), g_window, &sc, nullptr, nullptr, swapchain1.put()), "swap chain");
    factory->MakeWindowAssociation(g_window, DXGI_MWA_NO_ALT_ENTER);
    Ptr<IDXGISwapChain3> swapchain;
    Check(swapchain1->QueryInterface(IID_PPV_ARGS(swapchain.put())), "swap chain 3");
    {
        int dxgi_cs = -1;
        switch (hdr->color_space)
        {
        case 1u: dxgi_cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709; break;
        case 2u: dxgi_cs = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709; break;
        case 3u: dxgi_cs = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020; break;
        default: break;
        }
        if (sdrhdr.on)
        {   // SDR GAME, HDR OUT: this chain is HDR10, whatever the game's chain is
            const HRESULT hr = swapchain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            Log("swap chain %ux%u format %u, HDR10 for an SDR game (SDR game, HDR out; hr=0x%08lX)", width, height,
                static_cast<unsigned>(sc.Format), static_cast<unsigned long>(hr));
            if (FAILED(hr))
            {
                if (sc.Format != color_fmt) Fail("SDR game, HDR out: the swap chain did not take HDR10 (HostSdrHdr=0 in mgpu.ini turns it off)", hr);
                sdrhdr.on = false; g_sdrhdr_state = 4;
                (void)swapchain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            }
        }
        else if (dxgi_cs >= 0)
        {
            const HRESULT hr = swapchain->SetColorSpace1(static_cast<DXGI_COLOR_SPACE_TYPE>(dxgi_cs));
            Log("swap chain %ux%u format %u, colour space %d as the game's chain states it (hr=0x%08lX)", width, height,
                hdr->color_fmt, dxgi_cs, static_cast<unsigned long>(hr));
        }
        else Log("swap chain %ux%u format %u; the game's chain never stated a colour space this program knows, so none is set",
                 width, height, hdr->color_fmt);
    }

    // ---- the shared objects ----
    const auto open_shared = [&](const wchar_t *what, int k, REFIID iid, void **out) {
        HANDLE h = nullptr;
        HRESULT hr = device->OpenSharedHandleByName(name_of(what, k), GENERIC_ALL, &h);
        if (SUCCEEDED(hr)) { hr = device->OpenSharedHandle(h, iid, out); CloseHandle(h); }
        if (FAILED(hr)) { Log("shared object %ls could not be opened", name); Fail("open shared object", hr); }
    };
    Ptr<ID3D12Fence> link_fence;
    open_shared(L"fence", -1, IID_PPV_ARGS(link_fence.put()));
    Ptr<ID3D12Resource> s_col[4], s_dep[4], s_mv[4];
    for (UINT k = 0; k < ring; ++k)
    {
        open_shared(L"c", static_cast<int>(k), IID_PPV_ARGS(s_col[k].put()));
        if (have_depth) open_shared(L"d", static_cast<int>(k), IID_PPV_ARGS(s_dep[k].put()));
        if (have_mvec) open_shared(L"m", static_cast<int>(k), IID_PPV_ARGS(s_mv[k].put()));
    }
    // see THE HUD-LESS FRAME: h<k>, when the add-on made them like the frame
    Ptr<ID3D12Resource> s_hl[4];
    const bool hl_have = hdr->hl_fmt != 0u && hdr->hl_fmt == hdr->color_fmt && hdr->hl_w == hdr->width && hdr->hl_h == hdr->height;
    if (hl_have)
        for (UINT k = 0; k < ring; ++k) open_shared(L"h", static_cast<int>(k), IID_PPV_ARGS(s_hl[k].put()));
    Log("shared textures and fence opened%s", hl_have ? " (with the HUD-less frame's)" :
        (hdr->hl_fmt != 0u ? " (the HUD-less frame's are not like the frame: not used)" : " (no HUD-less frame this session)"));

    // ---- this program's own textures: depth copy, vectors at the depth's size ----
    const bool fg_inputs = have_depth && have_mvec && standin != 0;
    const UINT fw = hdr->depth_w, fh = hdr->depth_h;   // the size frame generation gets depth and vectors at
    const D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    // the shared frame while this program reads it: copied to the back buffer, and read by the on-screen display's pass
    const D3D12_RESOURCE_STATES kColRead = D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Ptr<ID3D12Resource> depth, motion;
    Ptr<ID3D12DescriptorHeap> heap;
    Ptr<ID3D12RootSignature> signature;
    Ptr<ID3D12PipelineState> pso;
    UINT step = 0;
    if (fg_inputs)
    {
        MakeTexture(device.get(), fw, fh, static_cast<DXGI_FORMAT>(hdr->depth_fmt), D3D12_RESOURCE_FLAG_NONE, kRead, depth.put(), "depth copy");
        MakeTexture(device.get(), fw, fh, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kRead, motion.put(), "vectors");
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = 5;   // 0..3 the shared vectors of each set, 4 this program's vectors
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(heap.put())), "descriptor heap");
        step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (UINT k = 0; k < ring; ++k)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
            handle.ptr += static_cast<SIZE_T>(k) * step;
            device->CreateShaderResourceView(s_mv[k].get(), nullptr, handle);
        }
        {
            D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
            handle.ptr += static_cast<SIZE_T>(4) * step;
            device->CreateUnorderedAccessView(motion.get(), nullptr, nullptr, handle);
        }
        D3D12_DESCRIPTOR_RANGE ranges[2] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1;
        D3D12_ROOT_PARAMETER root[3] = {};
        root[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root[0].DescriptorTable.NumDescriptorRanges = 1;
        root[0].DescriptorTable.pDescriptorRanges = &ranges[0];
        root[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root[1].DescriptorTable.NumDescriptorRanges = 1;
        root[1].DescriptorTable.pDescriptorRanges = &ranges[1];
        root[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root[2].Constants.Num32BitValues = 4;
        D3D12_ROOT_SIGNATURE_DESC root_desc = {};
        root_desc.NumParameters = 3;
        root_desc.pParameters = root;
        Ptr<ID3DBlob> blob, errors;
        Check(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()), "root signature");
        Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put())),
              "root signature object");
        Ptr<ID3DBlob> code, cerr;
        Check(D3DCompile(kShader, sizeof(kShader) - 1, "vectors", nullptr, nullptr, "main", "cs_5_0", 0, 0, code.put(), cerr.put()), "shader");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc = {};
        pso_desc.pRootSignature = signature.get();
        pso_desc.CS.pShaderBytecode = code->GetBufferPointer();
        pso_desc.CS.BytecodeLength = code->GetBufferSize();
        Check(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(pso.put())), "pipeline");
    }
    else Log("NO frame generation inputs this arm (%s): frames are shown as they come, nothing can be generated",
             standin == 0 ? "--standin none" : (!have_depth ? "the add-on has no depth" : "the add-on has no vectors"));

    Ptr<ID3D12CommandAllocator> allocator;
    Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put())), "allocator");
    Ptr<ID3D12GraphicsCommandList> list;
    Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr, IID_PPV_ARGS(list.put())), "command list");
    Check(list->Close(), "close first list");
    Ptr<ID3D12Fence> fence;
    Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())), "fence");
    HANDLE done_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fence_value = 0;
    // THE GPU IS WAITED FOR UNTIL IT IS DONE (2026-12-25). This waited once and took the event for the answer. A wait that ran
    // out (1 s in the main loop) left its request standing: the event came later, was taken for the NEXT frame's, and from
    // then on every wait ended one frame early - the command allocator was reset under work the GPU was still doing, and
    // the GPU hung (DEVICE_HUNG) within seconds. Seen each time MFG Unlock's Frame Warp set itself up (its preparation
    // holds the queue for over 1 s; "GPU waits over 1 s 1", then the hang). Now the fence's value is the answer, whatever
    // the event says, and the main loop goes on only when the frame is finished (or the device is gone: the value is then
    // the largest there is).
    const auto gpu_rest = [&](DWORD ms) {
        const ULONGLONG from = GetTickCount64();
        while (fence->GetCompletedValue() < fence_value)
        {
            const ULONGLONG gone = GetTickCount64() - from;
            if (gone >= ms) return false;
            if (FAILED(fence->SetEventOnCompletion(fence_value, done_event))) return false;
            WaitForSingleObject(done_event, static_cast<DWORD>(ms - gone));
        }
        return true;
    };
    const auto wait_gpu = [&](DWORD ms) {
        if (FAILED(queue->Signal(fence.get(), ++fence_value))) return false;
        return gpu_rest(ms);
    };

    // ---- NGX and the stand-in DLSS SR ----
    NVSDK_NGX_Parameter *params = nullptr;
    NVSDK_NGX_Handle *dlss = nullptr;
    EvaluateFn evaluate = nullptr;
    ReleaseFn release = nullptr;
    CreateFn create = nullptr;
    Ptr<ID3D12Resource> dummy_in, dummy_out;
    bool standin_full = (standin == 2);
    // (Re)makes the stand-in. DLSS refuses an evaluation whose render area is outside the range it was made for, and the
    // render area has to be the whole depth (MFG Unlock takes the depth's and the vectors' extents from it). So the
    // input is always the depth's size. native: the output is that size too (the cheapest DLSS there is for it).
    // full: the output is the frame's size, a real DLSS SR pass; only if the native one is refused.
    const auto make_standin = [&](bool full) -> bool {
        if (dlss != nullptr) { wait_gpu(20000); release(dlss); dlss = nullptr; }
        const UINT rw = fw, rh = fh, ow = full ? width : fw, oh = full ? height : fh;
        MakeTexture(device.get(), rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, dummy_in.put(), "stand-in input");
        // The texture it writes to is the frame's size whichever of the two (see AT THE FRAME'S SIZE): the native one
        // fills the top left of it, and the add-on takes "the upscaler's output size" from the texture.
        const bool roomy = width >= ow && height >= oh;
        MakeTexture(device.get(), roomy ? width : ow, roomy ? height : oh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dummy_out.put(), "stand-in output");
        Check(allocator->Reset(), "allocator reset (stand-in)");
        Check(list->Reset(allocator.get(), nullptr), "list reset (stand-in)");
        params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
        params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        params->Set(NVSDK_NGX_Parameter_Width, rw);
        params->Set(NVSDK_NGX_Parameter_Height, rh);
        params->Set(NVSDK_NGX_Parameter_OutWidth, ow);
        params->Set(NVSDK_NGX_Parameter_OutHeight, oh);
        params->Set(NVSDK_NGX_Parameter_PerfQualityValue,
                    static_cast<int>(full ? NVSDK_NGX_PerfQuality_Value_MaxPerf : NVSDK_NGX_PerfQuality_Value_DLAA));
        // The flags are what MFG Unlock reads the vectors' and the depth's meaning from: vectors at the depth's
        // size ("low res"), depth direction as the game's.
        int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        if (hdr->depth_inverted) flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        // the render area: the whole depth, which is what the feature is made for
        params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, fw);
        params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, fh);
        NVSDK_NGX_Handle *h = nullptr;
        const NVSDK_NGX_Result r = create(list.get(), NVSDK_NGX_Feature_SuperSampling, params, &h);
        Check(list->Close(), "close list (stand-in)");
        ID3D12CommandList *ls[] = { list.get() };
        queue->ExecuteCommandLists(1, ls);
        wait_gpu(20000);
        if (NVSDK_NGX_FAILED(r) || h == nullptr)
        {
            Log("stand-in DLSS SR (%s, %ux%u -> %ux%u) could not be created: 0x%08lX", full ? "full" : "native", rw, rh, ow, oh,
                static_cast<unsigned long>(r));
            return false;
        }
        dlss = h;
        standin_full = full;
        Log("stand-in DLSS SR created (%s: %ux%u -> %ux%u, flags 0x%X). Its own picture is never shown; it carries the game's depth and vectors.",
            full ? "full" : "native", rw, rh, ow, oh, static_cast<unsigned>(flags));
        return true;
    };
    bool fg_ok = false;
    if (fg_inputs)
    {
        const bool ngx_was_here = GetModuleHandleW(L"_nvngx.dll") != nullptr;
        HMODULE ngx = LoadNgxCore();
        if (ngx == nullptr) Log("no _nvngx.dll (the NVIDIA driver's NGX core): no frame generation inputs");
        else
        {
            Log("the NGX core: %ls (%s)", ModulePath(ngx).c_str(),
                ngx_was_here ? "the copy already loaded in this process" : "loaded here, from the registry's path - none was loaded yet");
            const auto init = reinterpret_cast<InitProjectFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_Init_ProjectID"));
            const auto capabilities = reinterpret_cast<ParamsFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
            const auto allocate = reinterpret_cast<ParamsFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_AllocateParameters"));
            create = reinterpret_cast<CreateFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"));
            evaluate = reinterpret_cast<EvaluateFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
            release = reinterpret_cast<ReleaseFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_ReleaseFeature"));
            if (!init || !capabilities || !create || !evaluate || !release) Log("the NGX core lacks an entry point: no frame generation inputs");
            else
            {
                std::wstring folder_noslash = folder;
                if (!folder_noslash.empty() && folder_noslash.back() == L'\\') folder_noslash.pop_back();
                const wchar_t *paths[] = { folder_noslash.c_str() };
                NVSDK_NGX_FeatureCommonInfo info = {};
                info.PathListInfo.Path = paths;
                info.PathListInfo.Length = 1;
                info.LoggingInfo.LoggingCallback = NgxLog;
                info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
                // 2026-12-06: NGX's own lines come to NgxLog (into mgpu_host.log) and no longer to files of its own
                // beside this program (nvngx.log, nvngx_dlss*_*.log: paths of the player's PC in them). HostSlLog=1: as before.
                info.LoggingInfo.DisableOtherLoggingSinks = IniGet(L"HostSlLog", 0) == 0;
                NVSDK_NGX_Result result = init("7d2c9b4e-3a1f-4c6d-8e5b-1f0a2b3c4d5e", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                                               folder_noslash.c_str(), device.get(), NVSDK_NGX_Version_API, &info);
                NVSDK_NGX_Parameter *caps = nullptr;
                if (NVSDK_NGX_SUCCEED(result)) result = capabilities(&caps);
                if (NVSDK_NGX_FAILED(result) || caps == nullptr) Log("NGX init failed 0x%08lX: no frame generation inputs", static_cast<unsigned long>(result));
                else
                {
                    int available = -1;
                    unsigned int fir = 0;
                    caps->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
                    caps->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &fir);
                    Log("NGX init ok. DLSS SR available=%d (init result 0x%08X)", available, fir);
                    params = caps;
                    NVSDK_NGX_Parameter *own = nullptr;
                    if (allocate != nullptr && NVSDK_NGX_SUCCEED(allocate(&own)) && own != nullptr) params = own;
                    fg_ok = make_standin(standin_full);
                    if (!fg_ok && !standin_full) fg_ok = make_standin(true);
                }
            }
        }
        if (!fg_ok) Log("NO stand-in DLSS SR: frames are shown as they come, nothing can be generated");
    }

    // see A GAME ADD-ON'S DLSS 5 THROUGH THE STAND-IN CALL
    Nr nr;
    {
        ID3D12Resource *tframes[4] = { s_col[0].get(), s_col[1].get(), s_col[2].get(), s_col[3].get() };
        if (fw <= width && fh <= height && dummy_out.get() != nullptr &&
            nr.init(device.get(), color_fmt, hdr->color_space == 3u, fw, fh, width, height, ring, tframes, dummy_out.get()))
        {
            g_nr_state = 1;
            Log("DLSS 5 relay (a game add-on's DLSS 5 through the stand-in call): ready, %s picture %ux%u; before the upscaler it is worked on at %ux%u, "
                "after the upscaler and after tone mapping at %ux%u; %s",
                hdr->color_space == 3u ? "HDR10" : "SDR", width, height, fw, fh, width, height, g_nr ? "ON" : "off (the panel)");
        }
        else { g_nr_state = -1; Log("DLSS 5 relay (a game add-on's DLSS 5 through the stand-in call): not available with this picture"); }
    }
    bool nr_was = false;
    unsigned long long nr_frames = 0;
    bool dummy_read = false;   // the stand-in's output is readable (after a frame of the relay), not in UNORDERED_ACCESS
    // see AFTER TONE MAP
    Tm tm;
    if (g_nr_state == 1) tm.init(device.get(), hdr->color_space == 3u);
    // see THE HUD-LESS FRAME
    Hl hl;
    UiPlace ui_place;
    if (hl_have)
    {
        ID3D12Resource *hframes[4] = { s_col[0].get(), s_col[1].get(), s_col[2].get(), s_col[3].get() };
        ID3D12Resource *hhls[4] = { s_hl[0].get(), s_hl[1].get(), s_hl[2].get(), s_hl[3].get() };
        if (hl.init(device.get(), color_fmt, hdr->width, hdr->height, ring, hframes, hhls))
        {
            g_hl_state = 1;
            g_hl_tag_w = hdr->width; g_hl_tag_h = hdr->height; g_hl_tag_fmt = hdr->color_fmt;
            // see WHERE THE HUD STANDS: only for the game it was measured in
            if (IniGet(L"HostUiPlace", 1) != 0 && GetFileAttributesW((SelfFolder() + L"..\\Cyberpunk2077.exe").c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                ui_place.light = hdr->color_space == 3u && hdr->color_fmt == static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM);
                if (ui_place.init(device.get(), hdr->width, hdr->height, ring, hframes, hhls, hl.uio.get())) hl.place = &ui_place;
                Log("the UI layer: %s", hl.place != nullptr ? "its place worked out as Cyberpunk 2077 bends it, with its shadow and its light; marks that go with the scene are left to it (HostUiPlace=0: as in v1.1.4)"
                                                            : "its place could NOT be worked out, it is told as in v1.1.4");
            }
            if (g_nr_state == 1) { nr.attach_hl(device.get(), hl.hlo.get()); hl.attach_fin(device.get(), nr.fin.get()); }
            Log("the HUD-less frame: ready (%ux%u format %u); %s; with DLSS 5 of the relay %s",
                hdr->width, hdr->height, hdr->color_fmt, g_hl_enable ? "used once the add-on sends it" : "switched off in the panel",
                hl.comp_ok ? "it goes into DLSS 5 in place of the frame and the HUD is put back after" :
                             "it is NOT used (this card cannot read the frame's format in a shader's UAV)");
        }
        else Log("the HUD-less frame: could NOT be set up here: frames go without it");
    }
    bool hl_was = false, ui_was = false;
    Ptr<ID3D12Resource> hl_dump_rb[2];               // PrintScreen: the frame and its HUD-less frame, read back
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT hl_dump_fp = {};
    unsigned long long hl_dump_at = 0ull;            // the frame they were taken from (0 = none pending)
    bool tm_was = false;
    unsigned long long tm_frames = 0;
    if (sdrhdr.on)
    {   // SDR GAME, HDR OUT: its texture and views (the relay's finished frame, when there is a relay)
        ID3D12Resource *sframes[4] = { s_col[0].get(), s_col[1].get(), s_col[2].get(), s_col[3].get() };
        if (!sdrhdr.attach(device.get(), color_fmt, width, height, ring, sframes, g_nr_state == 1 ? nr.fin.get() : nullptr))
            Fail("SDR game, HDR out: its texture could not be made (HostSdrHdr=0 in mgpu.ini turns it off)");
    }
    // see THE HUD, FOUND BY WHAT STAYS ON THE SCREEN. Its textures (some 80 MiB at 4K) and its two shaders are made when
    // the switch is on - at the start, or at the frame it is switched on in the panel (2026-12-09: they were made at
    // every start, switch or no switch).
    HudFind find;
    unsigned long long find_fresh = 0, find_last = 0;   // fresh frames counted, and the one detect ran on last
    bool find_can = false, find_tried = false;
    unsigned find_off = 0;        // fresh frames since it was switched off in the panel with its textures still made
    if (!fg_inputs || motion.get() == nullptr)
        Log("the HUD found by what stays on the screen: not possible (no vectors for frame generation this session)");
    else if (color_fmt != DXGI_FORMAT_R10G10B10A2_UNORM && color_fmt != DXGI_FORMAT_R8G8B8A8_UNORM && color_fmt != DXGI_FORMAT_B8G8R8A8_UNORM)
    {
        g_find_state = 5;
        Log("the HUD found by what stays on the screen: not for this picture format (%u)", hdr->color_fmt);
    }
    else find_can = true;
    const auto find_setup = [&]()
    {
        find_tried = true;
        ID3D12Resource *fframes[4] = { s_col[0].get(), s_col[1].get(), s_col[2].get(), s_col[3].get() };
        const DXGI_FORMAT show_fmt = g_hud_find_show == 0 ? DXGI_FORMAT_UNKNOWN : (sdrhdr.on ? DXGI_FORMAT_R10G10B10A2_UNORM : color_fmt);
        if (find.init(device.get(), hdr->width, hdr->height, ring, fframes, motion.get(), sdrhdr.on ? sdrhdr.out.get() : nullptr, show_fmt))
        {
            g_find_state = 1;
            if (g_hl_tag_w == 0u) { g_hl_tag_w = hdr->width; g_hl_tag_h = hdr->height; }
            Log("the HUD found by what stays on the screen: ready (marks at %ux%u)%s", find.hw, find.hh,
                g_hud_find_show == 0 ? "" : (find.show.get() != nullptr ? " | TEST: the found HUD is tinted magenta on the picture (HostHudFindShow)"
                                                                          : " | TEST asked for (HostHudFindShow) but not possible with this picture format"));
        }
        else
        {
            g_find_state = 0;
            Log("the HUD found by what stays on the screen: could NOT be set up here");
        }
    };
    if (find_can && g_hud_find) find_setup();
    else if (find_can) Log("the HUD found by what stays on the screen: switched off in the panel (HostHudFind); set up when it is switched on");
    Osd osd;
    // Set up when a switch is on - now or later, the panel changes them while playing.
    const auto osd_start = [&] {
        if (osd.ok || osd.tried || hdr->osd_flags == 0u) return;
        osd.tried = true;
        const unsigned sc = hdr->osd_scale10 ? hdr->osd_scale10 : 20u;
        ID3D12Resource *frames[4] = { s_col[0].get(), s_col[1].get(), s_col[2].get(), s_col[3].get() };
        if (sdrhdr.on) { for (int q = 0; q < 4; ++q) frames[q] = sdrhdr.out.get(); }   // the display's text goes on the HDR picture
        if (osd.init(device.get(), sdrhdr.on ? DXGI_FORMAT_R10G10B10A2_UNORM : color_fmt, sdrhdr.on || hdr->color_space == 3u, sc, sdrhdr.on ? 4u : ring, frames))
            Log("on-screen display on (switches 0x%X, corner %u, scale x%.1f, %s)", static_cast<unsigned>(hdr->osd_flags),
                static_cast<unsigned>(hdr->osd_corner), sc / 10.0, osd.blend ? "see-through panel" : "opaque box");
        else Log("on-screen display could not be set up for format %u: off", hdr->color_fmt);
    };
    osd_start();
    const double qpf = hdr->qpc_freq > 0 ? static_cast<double>(hdr->qpc_freq) : 1.0;
    const auto ms = [&](long long a, long long b) { return static_cast<double>(b - a) * 1000.0 / qpf; };
    // THE HUD REGION IN TILES (2026-12-07; host_link_proto.h says what it is). The HUD-less step counts, tile by tile,
    // the pixels of h<k> that are HUD (they differ from the frame / the layer covers them). A tile that held any within
    // the last 4 s is in the set the add-on is told; it carries those and, in turn, a sixteenth of the others - a tile
    // it did not carry reads "no HUD" here (the add-on fills it with the frame, or with nothing), which is right for
    // a tile outside the set. The add-on follows the set only while this side measures (hl_tile_on).
    static uint32_t tile_cnt[MGPU_LINK_TILE_WORDS * 32u];
    static long long tile_seen[MGPU_LINK_TILE_WORDS * 32u];
    static uint32_t tile_was[MGPU_LINK_TILE_WORDS * 32u];      // see WHERE THE HUD STANDS: the counts of the frame before
    static long long tile_next[MGPU_LINK_TILE_WORDS * 32u];    // when a tile beside this one last changed
    long long t_tile_meas = 0, t_tile_log = 0;
    unsigned tile_lines = 0;
    g_tile_total = hl.ok ? hl.ttotal : 0u;
    g_tile_whole = hdr->width * hdr->height * 4u;
    hdr->hl_tile_on = 0u;
    const auto tiles_step = [&](long long now)
    {
        if (!hl.tiles(tile_cnt)) return;
        t_tile_meas = now;
        uint32_t nb[MGPU_LINK_TILE_WORDS] = {};
        unsigned act = 0;
        if (hl.place != nullptr)
        {   // see WHERE THE HUD STANDS: a mark that moves is in the next tile before that is measured (two frames late): the
            // tiles around one whose HUD changes by an eighth come as well, for a third of a second
            const int cols = static_cast<int>(hl.tcols), rows = static_cast<int>(hl.ttotal / hl.tcols);
            for (int i = 0; i < static_cast<int>(hl.ttotal); ++i)
            {
                const uint32_t c = tile_cnt[i], b = tile_was[i];
                tile_was[i] = c;
                if ((c > b ? c - b : b - c) * 8u <= (c > b ? c : b)) continue;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx)
                    {
                        const int x = i % cols + dx, y = i / cols + dy;
                        if (x >= 0 && x < cols && y >= 0 && y < rows) tile_next[y * cols + x] = now;
                    }
            }
        }
        for (UINT i = 0; i < hl.ttotal; ++i)
        {
            if (tile_cnt[i] != 0u) tile_seen[i] = now;
            if ((tile_seen[i] != 0 && ms(tile_seen[i], now) < 4000.0) || (tile_next[i] != 0 && ms(tile_next[i], now) < 330.0)) { nb[i >> 5] |= 1u << (i & 31u); ++act; }
        }
        g_tile_act = act;
        for (UINT wd = 0; wd < MGPU_LINK_TILE_WORDS; ++wd)
            if (hdr->hl_tile_bits[wd] != nb[wd]) hdr->hl_tile_bits[wd] = nb[wd];
    };
    hdr->host_state = fg_ok ? 1u : 2u;
    Log("ready (%s). Waiting for frames.", fg_ok ? "with frame generation inputs" : "WITHOUT frame generation inputs");

    unsigned long long last = hdr->produced, presented = 0, skipped = 0, evaluated = 0, eval_failed = 0, resets = 0;
    unsigned long long bridge_seen = hdr->bridge_shows;
    // Who is in front. The game must be: this window never takes the focus, and when another program is in front
    // (Alt+Tab) the picture is taken away so that it does not lie over that program.
    HWND game_window = nullptr;
    long long away_since = 0;
    bool away = false;
    unsigned gave_back = 0, away_hides = 0;
    int front = 0;   // 0 nothing, 1 the game, 2 this program, 3 another program
    char front_class[64] = "";
    bool front_popup = false;     // the window in front is one of the game's own that is not its picture (see below)
    HWND ghost_fg = nullptr;      // see ANOTHER PROGRAM IN FRONT THAT IS NOT TO BE SEEN: the one last taken as nobody
    long long ghost_since = 0;    // when it was first found so
    bool ghost_asked = false;     // the game was asked to take the focus because of it
    unsigned ghost_lines = 0;
    long long t_find = 0;         // when the game's picture window was last looked for
    const DWORD self_pid = GetCurrentProcessId();
    // Frames that reach the display: the native swap chain's present count (Streamline's proxy hands the question
    // on), which counts generated frames too. mult = presents per frame of this program, smoothed.
    UINT count_prev = 0, count_osd = 0;
    bool count_have = false;
    double mult_ema = 1.0, call_ema_ms = -1.0, period_ema_ms = 26.0;
    long long t_prev_call = 0, t_osd = Qpc();
    long long t_stat = Qpc();                 // THE STATE, FOR THE PANEL: the two rates, counted over a second
    unsigned long long stat_presented = 0;
    UINT stat_count = 0;
    bool stat_count_have = false;
    unsigned long long osd_presented = 0;
    Stat st_mult;
    unsigned long long rep_presented = 0;
    long long t_start = Qpc(), t_report = t_start;
    unsigned patched_total = 0, shows = 0, hides = 0, slow_gpu = 0;
    Stat st_in, st_rec, st_wake, st_call, st_total, st_done, st_present;
    ID3D12CommandList *lists[] = { list.get() };
    if (fake_focus) patched_total += PatchFocusImports();

    // ---- the output side's panel: Home ----
    // The key is taken as a system hotkey, so the game never sees it. Open: this window stops being see-through for
    // the mouse and ReShade's overlay opens. THE GAME KEEPS THE FOCUS (see THE POINTER below): the add-on is told
    // through the header and has the game side's ReShade keep keys and mouse from the game meanwhile.
    // Closed (the key again, ReShade closing it, or another program in front): see-through again; nothing else changes.
    // Home: this panel. A system hotkey only while the game or this program is in front: in any other program Home
    // stays that program's key.
    bool hot_on = false, hot_said = false;
    const auto hot_set = [&](bool on) {
        if (!reshade_ok || on == hot_on) return;
        hot_on = on;
        if (!on) { UnregisterHotKey(g_window, kHotkeyId); return; }
        if (!RegisterHotKey(g_window, kHotkeyId, MOD_NOREPEAT, VK_HOME) && !hot_said)
        {
            hot_said = true;
            Log("panel: Home could not be taken as a hotkey (error %lu): the key is only watched, the game sees it too", GetLastError());
        }
    };
    // The key is watched as well, always: a game that reads the keyboard raw can keep registered hotkeys from
    // being delivered at all. Whichever way hears of the press first opens the panel; the other is ignored.
    // The game's rate in automatic mode: the display's rate / 1.04 / frames that reach the display per game frame. The
    // count is taken as steady once the same whole number came 45 frames in a row (a change of the multiplier in MFG
    // Unlock shows within about a second); the display's rate is asked every few seconds.
    unsigned mult_run_d = 0, mult_run_n = 0, mult_steady = 0, refresh_hz = 0;
    int auto_sent100 = 0, menu_sent100 = 0;
    // AUTOMATIC AND A MULTIPLIER THAT CLIMBS (2026-12-07; a report with MFG Unlock's dynamic multiplier on a 240 Hz
    // display). Automatic holds the game at "display rate / frames shown per game frame". A dynamic multiplier goes up
    // when the game's rate goes down. Together: the multiplier rises, automatic lowers the game for it, the multiplier
    // rises for that - up to the highest (x5, x6 with the game at 24, 20 fps). Seen for what it is by its order: the
    // multiplier rose within 20 s after automatic had lowered the game for a rise before it. Then automatic rests:
    // the game is not held (the add-on is sent the highest rate there is), and "not above the display's rate" still
    // keeps the output under the display's. After a minute without a change of the multiplier it is tried once more
    // (two rises by hand in a row look the same); if the multiplier climbs again, it rests until the mode is changed.
    unsigned auto_mult_prev = 0;
    long long t_auto_lowered = 0, t_auto_mult = 0;
    int auto_rest = 0;                 // 0 following the multiplier, 1 resting (tried again after a quiet minute), 2 resting for good
    bool auto_tried_again = false;
    long long t_refresh = 0;
    const auto display_hz = [&]() -> unsigned {
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof mi;
        const HMONITOR mon = MonitorFromWindow(g_window, MONITOR_DEFAULTTONEAREST);
        if (mon == nullptr || !GetMonitorInfoW(mon, &mi)) return 0u;
        DEVMODEW dm = {};
        dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return 0u;
        return dm.dmDisplayFrequency > 1u ? static_cast<unsigned>(dm.dmDisplayFrequency) : 0u;
    };
    // THE POINTER THAT STAYED ON SCREEN (2026-12-01 / 12-02). The game shows its own pointer whenever it gets the focus
    // back and keeps it until a movement key is pressed: after Alt+Tab that is the game's own behaviour (the user
    // checked it with ReShade alone, no add-on). After ReShade's own panel it does not happen - that panel never
    // takes the focus from the game; ReShade only keeps the input from it. This program's panel DID take the focus,
    // and gave it back on closing: to the game that was an Alt+Tab. So the panel no longer takes it:
    //   - this window keeps WS_EX_NOACTIVATE and only stops being see-through; the mouse reaches it because it lies
    //     under the pointer, the focus stays where it is;
    //   - hdr->host_panel_ms is stamped each loop while the panel is open; the add-on calls block_input_next_frame()
    //     on the game's runtime while the stamp is fresh, which also frees the pointer the game keeps in place.
    // The keys for this panel: see PanelKey. The add-on holds the game's input only once no key is down (hold_state
    // in the header, logged below): a key held while the hold began stayed down for the game.
    // Tried before and gone: the pointer set to where it is (no effect), an F24 key press (never run), this window
    // kept away for 0.4 s when the game came to the front (never run: the premise was wrong).
    // The mouse pointer, watched: each time it appears or goes, one line with what this program last did and how long ago.
    int cursor_was = -1;
    unsigned hold_was = 0;
    UINT ext_w_was = 0, ext_h_was = 0;   // the size of the game's own vector texture, as the last frame said it
    unsigned long long cam_shown = 0;    // the stream frame shown last (the game's camera step must start from it)
    // A frame's vectors lead back to the frame the add-on recorded before it. That is not always the frame this program
    // showed before it: this program leaves frames out when it is behind (see `skipped`). The add-on's running totals
    // (mgpu_link_slot::span_total16, cut_total16) say how many game frames lie between the two frames shown: the
    // vectors are stretched to that span, as the add-on itself does for frames it leaves out, or frame generation
    // starts afresh when a cut lay in between or the span is too long to stretch.
    bool vsync_was = false;
    unsigned even_more = 0, even_less = 0;   // frames with more / fewer presents on the display than the steady number
    unsigned even_dropped = 0;
    HANDLE even_timer = nullptr;
    unsigned even_frames = 0, even_early = 0, even_held = 0, even_over = 0, even_no_room = 0;
    double even_sum = 0.0, even_max = 0.0;
    int even_state_said = -1;
    uint16_t span_shown = 0, cut_shown = 0;
    bool span_have = false;
    unsigned long long span_stretched = 0, span_resets = 0;
    unsigned noin_run = 0, still_lines = 0;       // see A MENU: FRAMES WITHOUT THE GAME'S VECTORS
    bool still_was = false, still_reset = false;
    unsigned long long still_frames = 0;
    unsigned fit_fail_was = 0;
    unsigned cursor_lines = 0;
    bool poll_was = false;
    long long t_prev_any = 0, t_toggle = 0;
    unsigned keys_hotkey = 0, keys_watched = 0;
    unsigned panel_opens = 0, repeats = 0;
    double done_ema_ms = -1.0;
    const auto panel_set = [&](bool on, const char *why) {
        if (on == g_panel) return;
        if (on)
        {
            if (g_runtime == nullptr) { Log("panel: not opened (%s) - ReShade has no runtime on this program's window yet", why); return; }
            if (hdr->overlay_open) { Log("panel: not opened (%s) - the game's own ReShade panel is open", why); return; }
            LONG_PTR ex = GetWindowLongPtrW(g_window, GWL_EXSTYLE);
            ex &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);   // the mouse stops here; WS_EX_NOACTIVATE stays
            SetWindowLongPtrW(g_window, GWL_EXSTYLE, ex);
            g_panel = true;
            {   // what is down at this moment (the add-on waits for its release before it holds the game's input)
                char held[96] = ""; size_t at = 0;
                for (int vk = 1; vk < 255 && at + 6 < sizeof held; ++vk)
                    if (vk != VK_HOME && vk != VK_CANCEL && (GetAsyncKeyState(vk) & 0x8000) != 0)
                        at += static_cast<size_t>(snprintf(held + at, sizeof held - at, " 0x%02X", vk));
                Log("panel: keys and buttons down as it opens:%s", held[0] ? held : " none");
            }
            PanelKeys(true);
            Note(3, 0, 1);
            hdr->host_panel_ms = GetTickCount64();   // the add-on: keep keys and mouse from the game
            SetWindowPos(g_window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
            Mark("the panel opened");
            if (!visible) { visible = true; ++shows; }
            g_overlay_self = true;
            const bool opened = g_runtime->open_overlay(true, reshade::api::input_source::keyboard);
            g_overlay_self = false;
            g_overlay_said = -1;
            ++panel_opens;
            Log("panel: open (%s). ReShade's overlay %s. The game keeps the focus; this window takes the mouse. Home closes it.", why,
                opened ? "opened" : "did not change state");
        }
        else
        {
            if (g_runtime != nullptr)
            {
                g_overlay_self = true;
                (void)g_runtime->open_overlay(false, reshade::api::input_source::keyboard);
                g_overlay_self = false;
            }
            g_overlay_said = -1;
            g_panel = false;
            hdr->host_panel_ms = 0ull;   // the add-on: keys and mouse are the game's again
            PanelKeys(false);
            Note(3, 0, 0);
            LONG_PTR ex = GetWindowLongPtrW(g_window, GWL_EXSTYLE);
            ex |= WS_EX_NOACTIVATE;
            if (click_through) ex |= WS_EX_TRANSPARENT;
            SetWindowLongPtrW(g_window, GWL_EXSTYLE, ex);
            SetWindowPos(g_window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
            Mark("the panel closed");
            Log("panel: closed (%s). Key presses handed to the panel so far: %u", why, g_keys_fed);
        }
    };
    while (!g_quit)
    {
        (void)MsgWaitForMultipleObjects(1, &ev, FALSE, g_panel ? 8 : 50, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        int key = g_hotkey;   // 1 Home
        g_hotkey = 0;
        const bool by_hotkey = key != 0;
        if (reshade_ok)
        {   // the key watched as well: its press, once, and only with the game or this program in front
            const bool down = (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;
            if (down && !poll_was && key == 0 && (front == 1 || front == 2) && !(GetAsyncKeyState(VK_MENU) & 0x8000) &&
                !(GetAsyncKeyState(VK_SHIFT) & 0x8000) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000))
                key = 1;
            poll_was = down;
        }
        if (key != 0 && test_mode == 2)
        {   // HostTestWindow=2 (a test): Home brings this window to the front / gives the front back to the game
            key = 0;
            const long long t_key = Qpc();
            if (t_toggle == 0 || ms(t_toggle, t_key) > 400.0)
            {
                t_toggle = t_key;
                g_test_front = !g_test_front;
                LONG_PTR ex = GetWindowLongPtrW(g_window, GWL_EXSTYLE);
                if (g_test_front) ex &= ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE | WS_EX_TRANSPARENT);
                else { ex |= WS_EX_NOACTIVATE; if (click_through) ex |= WS_EX_TRANSPARENT; }
                SetWindowLongPtrW(g_window, GWL_EXSTYLE, ex);
                SetWindowPos(g_window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | (g_test_front ? 0u : SWP_NOACTIVATE));
                BOOL ok = FALSE;
                if (g_test_front) ok = SetForegroundWindow(g_window);
                else
                {
                    if (game_window == nullptr || !IsWindow(game_window)) game_window = FindGameWindow(game_pid);
                    if (game_window != nullptr) ok = SetForegroundWindow(game_window);
                }
                Log("HostTestWindow=2: Home - %s (%s)", g_test_front ? "this window to the front" : "the front back to the game",
                    ok ? "done" : "Windows did not allow it: a click does it");
            }
        }
        if (key != 0)
        {
            const long long t_key = Qpc();
            if (t_toggle == 0 || ms(t_toggle, t_key) > 400.0)   // one press heard both ways is one press
            {
                t_toggle = t_key;
                if (by_hotkey) ++keys_hotkey; else ++keys_watched;
                Log("Home heard (%s)", by_hotkey ? "as the registered hotkey" : "by watching the keyboard");
                if (hdr->overlay_open != 0 && !g_panel)
                {   // the game side's ReShade panel is up (opened before the picture came here): Home closes that one
                    hdr->game_panel_req = hdr->game_panel_req + 1u;
                    Log("panel: the game side's panel is open - the add-on is asked to close it");
                }
                else panel_set(!g_panel, "Home");
            }
        }
        else if (g_panel && g_overlay_said == 0) panel_set(false, "ReShade closed its overlay");
        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) && (GetAsyncKeyState('Q') & 0x8000))
        { Log("Ctrl+Alt+Q"); break; }
        if (hdr->quit) { Log("the add-on said stop"); break; }
        if (game != nullptr && WaitForSingleObject(game, 0) == WAIT_OBJECT_0) { Log("the game's process has ended"); break; }
        const long long t_wake = Qpc();
        if (seconds > 0.0 && ms(t_start, t_wake) >= seconds * 1000.0) break;
        ++hdr->host_heartbeat;
        if (g_panel) hdr->host_panel_ms = GetTickCount64();   // fresh while the panel is open (see THE POINTER above)
        if (hdr->mv_fit_fail != fit_fail_was)
        {
            fit_fail_was = hdr->mv_fit_fail;
            Log("the add-on could not set up the resampling of the game's vectors (step %u, hr=0x%08lX): after a change of the "
                "game's DLSS option frames come without vectors until the game is started again, as before.",
                fit_fail_was, static_cast<unsigned long>(hdr->mv_fit_hr));
        }
        {   // the add-on's side of it, each change once
            const unsigned hs = hdr->hold_state;
            if (hs != hold_was)
            {
                if (hs == 1u) Log("the game's input: not held yet - key 0x%02X is down, the add-on waits for its release", hdr->hold_vk);
                else if (hs == 2u && hdr->hold_vk != 0u)
                    Log("the game's input: HELD by the game side's ReShade although key 0x%02X is still down after %u ms - the game may keep it as pressed", hdr->hold_vk, hdr->hold_wait_ms);
                else if (hs == 2u) Log("the game's input: held by the game side's ReShade (%u ms after the panel opened)", hdr->hold_wait_ms);
                else Log("the game's input: the game's again");
                hold_was = hs;
                g_hold_now = static_cast<int>(hs);
                Note(4, 0, static_cast<unsigned char>(hs));
            }
        }

        {
            const HWND fg = GetForegroundWindow();   // the real answer: this program's own import is never patched
            DWORD fpid = 0;
            if (fg != nullptr) GetWindowThreadProcessId(fg, &fpid);
            front = fg == nullptr ? 0 : (fpid == game_pid ? 1 : (fpid == self_pid ? 2 : 3));
            // ANOTHER PROGRAM IN FRONT THAT IS NOT TO BE SEEN (2026-12-09, Wuthering Waves: after its log-in page - a
            // window of another process, class Chrome_WidgetWin_1 - was gone, this window stayed out of the way until
            // the user clicked the game; the log: "in front: another program" for 25 s more, with the game's own window
            // under the pointer in the middle of the screen). The page's window stays the FOREGROUND window after it
            // is hidden; nothing is in front of the game then. Such a window is nobody in front: this window comes back.
            // The game is asked to take the focus as well (once; Windows may refuse that to a program that is not in
            // front itself - then the first click on the picture does it, as before).
            // WHEN IT IS ASKED (2026-12-09, after the first release with this): it was asked at the first sight of such
            // a window - and the log showed three of those within a minute that were no log-in page at all: the
            // windows Windows itself puts in front for some tens of milliseconds while Alt+Tab is pressed (classes
            // ForegroundStaging, XamlExplorerHostIslandWindow). Windows refused all three; had it not, the game would
            // have taken the focus back in the middle of the user's Alt+Tab. So: only for a window that is STILL the
            // one in front after a second (the log-in page's was, for 25 s), and never for a window that is merely on
            // another display - the user clicked that one, it is where they want to be (and a refused request makes
            // the game's taskbar button flash).
            if (front == 3)
            {
                int why = 0;
                if (!WindowSeen(fg, screen, &why))
                {
                    front = 0;
                    char cls[64] = "";
                    if (fg != ghost_fg)
                    {
                        ghost_fg = fg; ghost_since = t_wake; ghost_asked = false;
                        GetClassNameA(fg, cls, sizeof cls);
                        if (ghost_lines < 20u)
                        {
                            ++ghost_lines;
                            Log("in front: a window of another program that is not to be seen (class %s: %s) - taken as nobody in front, this "
                                "window stays", cls,
                                why == 1 ? "not visible" : (why == 2 ? "minimised" : (why == 3 ? "no size" : (why == 4 ? "not on this display" : "cloaked"))));
                        }
                    }
                    else if (!ghost_asked && why != 4 && ms(ghost_since, t_wake) >= 1000.0)
                    {
                        ghost_asked = true;
                        if (game_window == nullptr || !IsWindow(game_window)) game_window = FindGameWindow(game_pid);
                        const BOOL took = game_window != nullptr ? SetForegroundWindow(game_window) : FALSE;
                        GetClassNameA(fg, cls, sizeof cls);
                        if (ghost_lines < 20u)
                        {
                            ++ghost_lines;
                            Log("in front: that window (class %s) is still the one in front after a second - the game asked to take the focus: %s",
                                cls, took ? "done" : "Windows did not allow it (a click on the picture does it)");
                        }
                    }
                }
                else ghost_fg = nullptr;
            }
            else if (front != 0) ghost_fg = nullptr;
            // A WINDOW OF THE GAME'S OWN THAT IS NOT ITS PICTURE (2026-12-06, Wuthering Waves: the log-in box did not
            // show; with Alt+Tab it did). The box is a window of its own (class #32770, a dialog) in the game's process.
            // "The game is in front" kept this window on top, over the box. Such a window is treated as another program
            // in front: this window steps aside until the game's picture window is in front again.
            // Which window is the picture's: the largest visible top-level window of the game's that has no owner
            // (FindGameWindow), looked for again while another one is in front. Taken for such a box only when it is
            // visible, not minimised, at least 20000 pixels and under nine tenths of the picture window's area, and not
            // one of this add-on's own - a hidden or tiny window a game keeps for its input is not one.
            bool popup = false;
            if (front == 1)
            {
                if (game_window == nullptr || !IsWindow(game_window) || (fg != game_window && ms(t_find, t_wake) > 250.0))
                {
                    game_window = FindGameWindow(game_pid);
                    t_find = t_wake;
                }
                if (game_window != nullptr && fg != game_window && IsWindowVisible(fg) && !IsIconic(fg))
                {
                    RECT a = {}, b = {};
                    char cls[64] = "";
                    GetClassNameA(fg, cls, sizeof cls);
                    if (strncmp(cls, "MGPU_", 5) != 0 && GetWindowRect(fg, &a) && GetWindowRect(game_window, &b))
                    {
                        const LONGLONG fa = static_cast<LONGLONG>(a.right - a.left) * static_cast<LONGLONG>(a.bottom - a.top);
                        const LONGLONG ga = static_cast<LONGLONG>(b.right - b.left) * static_cast<LONGLONG>(b.bottom - b.top);
                        popup = fa >= 20000 && fa * 10 < ga * 9;
                        if (popup && !front_popup)
                            Log("in front: a window of the game's own that is not its picture (class %s, %ldx%ld; the picture window is %ldx%ld): "
                                "this window steps aside so that it can be seen", cls, static_cast<long>(a.right - a.left),
                                static_cast<long>(a.bottom - a.top), static_cast<long>(b.right - b.left), static_cast<long>(b.bottom - b.top));
                    }
                }
                if (popup) front = 3;
                else if (front_popup) Log("in front: the game's picture window again");
            }
            if (front != 0) front_popup = popup;
            if (front != g_front) { g_front = front; Note(2, 0, static_cast<unsigned char>(front)); }
            hot_set(front == 1 || front == 2);
            if (front == 2)
            {   // this program in front: should never be (its window does not take the focus). The game gets it back.
                if (game_window == nullptr || !IsWindow(game_window)) game_window = FindGameWindow(game_pid);
                if (game_window != nullptr) { SetForegroundWindow(game_window); ++gave_back; }
            }
            if (front == 3)
            {
                if (away_since == 0) { away_since = t_wake; front_class[0] = 0; GetClassNameA(fg, front_class, sizeof front_class); }
            }
            else away_since = 0;
            away = front == 3 && ms(away_since, t_wake) > 250.0;
            // The panel is open and another program is in front: the user went elsewhere. The panel closes.
            if (away && g_panel) panel_set(false, front_popup ? "a window of the game's own is in front" : "another program is in front");
            if (away && visible)
            {
                ShowWindow(g_window, SW_HIDE); Mark("the window hidden");
                visible = false;
                ++hides;
                ++away_hides;
            }
        }
        // The game's ReShade overlay is open: it is drawn on the game's own picture, underneath this window.
        const bool overlay_open = hdr->overlay_open != 0;
        if (overlay_open && visible && !g_panel)
        {
            ShowWindow(g_window, SW_HIDE); Mark("the window hidden");
            visible = false;
            ++hides;
        }
        const unsigned long long n = hdr->produced;
        // With the panel open the picture goes on even when the game stops handing frames over (many games pause
        // or slow down without the focus): the last frame is shown again, so that ReShade keeps drawing its panel.
        const bool fresh = n != last;
        // Only when the game has handed nothing over for 100 ms (2026-12-03; it was 20 ms). The panel no longer takes the
        // focus, so the game keeps its rate while the panel is open; at 39 frames a second (25.6 ms apart) the 20 ms
        // rule showed one frame again between every two of the game's - with nothing moved in them, which Intel's
        // frame generation refuses (below) - and MFG Unlock's panel then read "waiting for compatible frame inputs".
        const bool repeat = !fresh && g_panel && last != 0ull && presented != 0ull && ms(t_prev_any, t_wake) > 100.0;
        if (!fresh && !repeat)
        {
            // The add-on's own thread showed a frame instead (a menu, a loading screen: no neural result): out of the
            // way at once, its window is underneath. A plain pause with no frame from either side keeps the last frame up.
            const unsigned long long b = hdr->bridge_shows;
            const bool bridge_showing = b != bridge_seen;
            bridge_seen = b;
            if (visible && bridge_showing && !g_panel)
            {
                ShowWindow(g_window, SW_HIDE); Mark("the window hidden");
                visible = false;
                ++hides;
            }
        }
        else
        {
            if (fresh)
            {
                // see THE CEILING AND THE FRAME AFTER A SLOW ONE: far too soon after the frame shown before, left out
                if (g_even_enable && g_even_state == 1 && g_even_min_ms > 0.0 && t_prev_call != 0 &&
                    g_even_min_ms - ms(t_prev_call, t_wake) > kEvenDropMs)
                {
                    skipped += n - last;      // this one, and any before it that were never taken
                    last = n;
                    bridge_seen = hdr->bridge_shows;
                    ++even_dropped;
                    hdr->host_skipped = skipped;
                    continue;
                }
                if (n > last + 1) skipped += n - last - 1;
                last = n;
                bridge_seen = hdr->bridge_shows;
            }
            else ++repeats;
            const UINT k = static_cast<UINT>((last - 1) % ring);
            const mgpu_link_slot meta = hdr->slot[k];
            // ---- A MENU: FRAMES WITHOUT THE GAME'S VECTORS (2026-12-05) ----
            // A game that stops its own DLSS in a menu or on a loading screen (Cyberpunk 2077) hands over frames with
            // neither vectors nor depth. Until this day such a frame went to the display with no stand-in call, so the
            // add-on that makes frames out of that call had nothing and the menu ran at the game's rate (the log of
            // 2026-12-05 22:40: 1242 frames, "frames on the display per frame of this program 1.00").
            // From the third such frame in a row they get the stand-in call too, saying that nothing moved: the depth
            // and the vectors are the last ones the game gave (or the empty textures), the vector scale is kStill, the
            // camera is the assumed one, and the first frame of it and the first with the game's vectors again start
            // frame generation afresh. One or two frames without vectors in the middle of play stay as they were (the
            // frame alone). An add-on's DLSS 5 is left out of these frames: it has nothing of the scene to go by.
            // The panel's switch (HostMenuFg) turns it off.
            const bool has_in = (meta.flags & (MGPU_LINK_HAS_DEPTH | MGPU_LINK_HAS_MVEC)) == (MGPU_LINK_HAS_DEPTH | MGPU_LINK_HAS_MVEC);
            if (fresh) { if (has_in) noin_run = 0u; else if (noin_run < 1000000u) ++noin_run; }
            if (fresh) ++find_fresh;
            if (find_can && !find_tried && g_hud_find) find_setup();   // switched on in the panel just now
            // Switched off in the panel: its textures are given back (2026-12-09: they stayed until the game ended) -
            // after 600 fresh frames, so that no list that used them is still running and a switch moved back and
            // forth makes nothing twice. Switched on again, they are made again (find_setup).
            if (find.ok && !g_hud_find)
            {
                if (fresh && ++find_off >= 600u)
                {
                    find.release();
                    find_tried = false; find_off = 0u;
                    g_find_state = 0;
                    Log("the HUD found by what stays on the screen: switched off in the panel - its textures are given back; set up again when it is switched on");
                }
            }
            else find_off = 0u;
            const bool still = fg_ok && !has_in && g_menu_fg && noin_run >= 3u;
            if (fresh && still != still_was)
            {
                still_was = still;
                still_reset = true;
                if (still_lines < 40u)
                {
                    ++still_lines;
                    if (still) Log("no vectors from the game for 3 frames (a menu, a loading screen; frame %llu): frame generation goes on with "
                                   "nothing moving, an add-on's DLSS 5 is left out until the vectors are back", meta.frame);
                    else Log("%s (frame %llu; %llu frame(s) went to frame generation with nothing moving so far)",
                             has_in ? "the game's vectors again: frame generation starts afresh with them" : "frame generation without the game's vectors switched off in the panel",
                             meta.frame, still_frames);
                }
            }
            const bool with_fg = fg_ok && (has_in || still);
            if (fake_focus && (presented % 120ull) == 0ull) patched_total += PatchFocusImports();

            Check(allocator->Reset(), "allocator reset");
            Check(list->Reset(allocator.get(), with_fg ? pso.get() : nullptr), "list reset");
            bool nr_shown = false;   // see A GAME ADD-ON'S DLSS 5 ...: this frame goes to the back buffer from nr.fin
            bool tm_shown = false;   // see AFTER TONE MAP: and pq and pqb are part of it
            bool hl_now = false, hl_in = false;   // see THE HUD-LESS FRAME: used this frame / h<k> made readable
            bool edge_now = false;                // see HUD EDGES: UI colour and alpha told beside the HUD-less colour
            bool ui_now = false;                  // THE UI LAYER: the HUD layer goes to frame generation this frame
            bool find_now = false;                // THE HUD, FOUND BY WHAT STAYS ON THE SCREEN: it is told this frame
            tm.poll(device.get());
            const D3D12_RESOURCE_BARRIER col_in = Transition(s_col[k].get(), D3D12_RESOURCE_STATE_COMMON, kColRead);
            list->ResourceBarrier(1, &col_in);
            if (with_fg && fresh && has_in)
            {
                D3D12_RESOURCE_BARRIER in[] = {
                    Transition(s_dep[k].get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                    Transition(s_mv[k].get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                    Transition(depth.get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST),
                    Transition(motion.get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) };
                list->ResourceBarrier(4, in);
                list->CopyResource(depth.get(), s_dep[k].get());
                ID3D12DescriptorHeap *heaps[] = { heap.get() };
                list->SetDescriptorHeaps(1, heaps);
                list->SetComputeRootSignature(signature.get());
                D3D12_GPU_DESCRIPTOR_HANDLE srv = heap->GetGPUDescriptorHandleForHeapStart(), uav = srv;
                srv.ptr += static_cast<UINT64>(k) * step;
                uav.ptr += static_cast<UINT64>(4) * step;
                list->SetComputeRootDescriptorTable(0, srv);
                list->SetComputeRootDescriptorTable(1, uav);
                const UINT constants[4] = { hdr->mvec_w, hdr->mvec_h, fw, fh };
                list->SetComputeRoot32BitConstants(2, 4, constants, 0);
                list->Dispatch((fw + 7) / 8, (fh + 7) / 8, 1);
                D3D12_RESOURCE_BARRIER out[] = {
                    Transition(s_dep[k].get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                    Transition(s_mv[k].get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
                    Transition(depth.get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead),
                    Transition(motion.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE) };
                list->ResourceBarrier(4, out);
                // (see AFTER TONE MAP: no texture of this size but `pq` goes from UNORDERED_ACCESS straight to readable)
                const D3D12_RESOURCE_BARRIER out2 = Transition(motion.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kRead);
                list->ResourceBarrier(1, &out2);
            }
            if (with_fg)
            {
                // The stand-in: its Color and Output are the dummies, its Depth and MotionVectors the game's. The render
                // area named at its creation is the whole depth, which is where MFG Unlock takes the extents from.
                // see A GAME ADD-ON'S DLSS 5 THROUGH THE STAND-IN CALL: steps 1 and 2
                // see THE HUD-LESS FRAME: in, and whether it is used (the share the frame before measured)
                if (hl.ok && g_hl_enable && !sdrhdr.on && fresh && has_in && (meta.flags & MGPU_LINK_HAS_UI) != 0u)
                {   // THE UI LAYER (Cyberpunk 2077: its HUD is drawn into a layer of its own, laid over the scene in the final
                    // pass - there is no picture without it): frame generation is told the HUD as UI colour and alpha
                    const double sh = hl.share();
                    if (sh >= 0.0) g_hl_share = sh;
                    tiles_step(t_wake);   // THE HUD REGION IN TILES: the same measurement, tile by tile
                    if (hl.place != nullptr)
                    {   // see WHERE THE HUD STANDS: how far the view turned since the frame before (from a tenth of a degree on)
                        static float was[3] = {};
                        const float *const f = meta.cam_fwd;
                        const float c[3] = { f[1] * was[2] - f[2] * was[1], f[2] * was[0] - f[0] * was[2], f[0] * was[1] - f[1] * was[0] };
                        const float turn = sqrtf(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]), px = turn * 0.5f * static_cast<float>(hdr->width);
                        ui_place.view_px = meta.cam_ok != 0u && turn > 0.00175f ? static_cast<UINT>(px < 200.0f ? px : 200.0f) : 0u;
                        memcpy(was, f, sizeof was);
                    }
                    hl.ui(list.get(), k, s_hl[k].get());
                    hl_in = true;
                    // a layer over half the frame is not a HUD (a menu drawn over everything, or - found by itself - the
                    // wrong texture): measured on the frame before, it is not told to frame generation
                    ui_now = !(sh >= 0.5);
                    if (ui_now) { ++g_hl_used_n; g_hl_state = 4; }
                    else { ++g_hl_refused_n; g_hl_state = 5; }
                    if (g_hl_dump_req != 0 && hl_dump_at == 0ull)
                    {   // PRINTSCREEN: the frame (set k) and the HUD layer as it came (h<k>, its bytes)
                        D3D12_RESOURCE_DESC dd = s_col[k]->GetDesc();
                        UINT rows = 0; UINT64 rowb = 0, total = 0;
                        device->GetCopyableFootprints(&dd, 0, 1, 0, &hl_dump_fp, &rows, &rowb, &total);
                        D3D12_HEAP_PROPERTIES rh = {};
                        rh.Type = D3D12_HEAP_TYPE_READBACK;
                        D3D12_RESOURCE_DESC bd = {};
                        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1;
                        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        bool made = true;
                        for (int i = 0; i < 2 && made; ++i)
                            if (hl_dump_rb[i].get() == nullptr)
                                made = SUCCEEDED(device->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                                 nullptr, IID_PPV_ARGS(hl_dump_rb[i].put())));
                        if (made)
                        {
                            const D3D12_RESOURCE_BARRIER t0 = Transition(s_hl[k].get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
                            list->ResourceBarrier(1, &t0);
                            ID3D12Resource *srcs[2] = { s_col[k].get(), s_hl[k].get() };
                            for (int i = 0; i < 2; ++i)
                            {
                                D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
                                a.pResource = srcs[i]; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; a.SubresourceIndex = 0;
                                b.pResource = hl_dump_rb[i].get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; b.PlacedFootprint = hl_dump_fp;
                                list->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
                            }
                            const D3D12_RESOURCE_BARRIER t1 = Transition(s_hl[k].get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                            list->ResourceBarrier(1, &t1);
                            hl_dump_at = meta.frame;
                        }
                        else { g_hl_dump_req = 0; Log("the UI layer: the two pictures could not be kept (no readback memory)"); }
                    }
                }
                else if (hl.ok && g_hl_enable && !sdrhdr.on && fresh && has_in && (meta.flags & MGPU_LINK_HAS_HUDLESS) != 0u)
                {
                    const double sh = hl.share();
                    if (sh >= 0.0) g_hl_share = sh;
                    tiles_step(t_wake);   // THE HUD REGION IN TILES: the same measurement, tile by tile
                    hl.in(list.get(), k, s_hl[k].get());
                    hl_in = true;
                    if (g_hl_dump_req != 0 && hl_dump_at == 0ull)
                    {   // THE TWO PICTURES ON PRINTSCREEN: the frame (set k) and what came as its HUD-less frame (hlo, as copied)
                        D3D12_RESOURCE_DESC dd = s_col[k]->GetDesc();
                        UINT rows = 0; UINT64 rowb = 0, total = 0;
                        device->GetCopyableFootprints(&dd, 0, 1, 0, &hl_dump_fp, &rows, &rowb, &total);
                        D3D12_HEAP_PROPERTIES rh = {};
                        rh.Type = D3D12_HEAP_TYPE_READBACK;
                        D3D12_RESOURCE_DESC bd = {};
                        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1;
                        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        bool made = true;
                        for (int i = 0; i < 2 && made; ++i)
                            if (hl_dump_rb[i].get() == nullptr)
                                made = SUCCEEDED(device->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                                 nullptr, IID_PPV_ARGS(hl_dump_rb[i].put())));
                        if (made)
                        {
                            const D3D12_RESOURCE_STATES kRd2 = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                            const D3D12_RESOURCE_BARRIER t0 = Transition(hl.hlo.get(), kRd2, D3D12_RESOURCE_STATE_COPY_SOURCE);
                            list->ResourceBarrier(1, &t0);
                            ID3D12Resource *srcs[2] = { s_col[k].get(), hl.hlo.get() };
                            for (int i = 0; i < 2; ++i)
                            {
                                D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
                                a.pResource = srcs[i]; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; a.SubresourceIndex = 0;
                                b.pResource = hl_dump_rb[i].get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; b.PlacedFootprint = hl_dump_fp;
                                list->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
                            }
                            const D3D12_RESOURCE_BARRIER t1 = Transition(hl.hlo.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kRd2);
                            list->ResourceBarrier(1, &t1);
                            hl_dump_at = meta.frame;
                        }
                        else { g_hl_dump_req = 0; Log("the HUD-less frame: the two pictures could not be kept (no readback memory)"); }
                    }
                    hl_now = sh >= 0.0 && sh < 0.35 && !(g_nr && g_nr_state == 1 && !hl.comp_ok);
                    if (hl_now) { ++g_hl_used_n; g_hl_state = 2; }
                    edge_now = hl_now && g_hud_edge > 0 && hl.edge_ok;   // see HUD EDGES
                    if (edge_now) hl.edge(list.get(), k, static_cast<UINT>(g_hud_edge));
                    else if (sh >= 0.35) { ++g_hl_refused_n; g_hl_state = 3; }
                }
                if (ui_now != ui_was && fresh)
                {
                    ui_was = ui_now;
                    static unsigned ui_lines = 0;
                    if (ui_lines < 60u)
                    {
                        ++ui_lines;
                        Log("the UI layer: %s (frame %llu; the HUD covered %.1f%% of the frame as last measured)",
                            ui_now ? "USED from here on - frame generation is told the HUD as UI colour and alpha" :
                                     (g_hl_share >= 0.5 ? "not used now: it covers over half the frame (a menu, or not a HUD)" : "not used now"),
                            meta.frame, g_hl_share * 100.0);
                    }
                }
                if (hl_now != hl_was && fresh)
                {
                    hl_was = hl_now;
                    static unsigned hl_lines = 0;
                    if (hl_lines < 60u)
                    {
                        ++hl_lines;
                        Log("the HUD-less frame: %s (frame %llu; %.1f%% of the frame differs from it as last measured; used %llu, not used %llu so far)",
                            hl_now ? "USED from here on - frame generation is told what the HUD is" :
                                     (!g_hl_enable ? "switched off in the panel" :
                                      ((meta.flags & MGPU_LINK_HAS_HUDLESS) == 0u ? "not sent with this frame" :
                                       (g_hl_share >= 0.35 ? "not used from here on: too much of the frame differs (a menu over everything?)" : "not used"))),
                            meta.frame, g_hl_share * 100.0, g_hl_used_n, g_hl_refused_n);
                    }
                }
                const bool nr_now = g_nr && g_nr_state == 1 && fresh && has_in;
                if (g_nr != nr_was)
                {
                    nr_was = g_nr;
                    Log("DLSS 5 relay %s (frames through it so far %llu, picture white %d nits)", g_nr ? (g_nr_state == 1 ? "ON" : "asked for, not available") : "off",
                        nr_frames, g_nr_white);
                }
                if (nr_now)
                {
                    nr.in(list.get(), hl_now ? 18u : k, g_nr_white);   // 18: the HUD-less frame (see THE HUD-LESS FRAME)
                    // The stand-in's output has to ENTER UNORDERED_ACCESS in the batch. It rests readable after a frame of
                    // this; coming from a frame without it, it leaves UNORDERED_ACCESS first.
                    D3D12_RESOURCE_BARRIER before[] = {
                        Transition(nr.base.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                        Transition(dummy_out.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE) };
                    list->ResourceBarrier(dummy_read ? 1u : 2u, before);
                    D3D12_RESOURCE_BARRIER hand[] = {
                        Transition(nr.pic.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead),
                        Transition(dummy_out.get(), dummy_read ? kRead : D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                        Transition(nr.base.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kRead) };
                    list->ResourceBarrier(3, hand);      // the hand-over batch the add-on's pass before the upscaler waits for
                    dummy_read = false;
                    ++nr_frames;
                }
                else if (dummy_read)
                {   // a frame without the relay: the stand-in writes its output
                    const D3D12_RESOURCE_BARRIER plain = Transition(dummy_out.get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    list->ResourceBarrier(1, &plain);
                    dummy_read = false;
                }
                nr_shown = nr_now;
                params->Set(NVSDK_NGX_Parameter_Color, nr_now ? nr.pic.get() : dummy_in.get());
                params->Set(NVSDK_NGX_Parameter_Output, dummy_out.get());
                params->Set(NVSDK_NGX_Parameter_Depth, depth.get());
                params->Set(NVSDK_NGX_Parameter_MotionVectors, motion.get());
                params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.f);
                params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.f);
                // vectors x scale = pixels at the game's vector extent; the vectors now sit at the depth's size
                // The same frame again (the panel is open, the game hands nothing over): nothing moved (see kStill).
                // THE GAME'S DLSS OPTION CHANGED WHILE PLAYING: its vectors have another size from then on. The add-on
                // resamples them to the shared textures' size on the game's card (their values untouched) and says the
                // size they were written for with each frame: that one is the "game's vector extent" for the scale.
                const UINT ew = meta.mv_ext_w != 0u ? meta.mv_ext_w : hdr->mvec_w, eh = meta.mv_ext_h != 0u ? meta.mv_ext_h : hdr->mvec_h;
                const bool ext_new = fresh && has_in && (ew != ext_w_was || eh != ext_h_was);
                if (ext_new)
                {
                    if (ext_w_was != 0u)
                        Log("the game's vectors are %ux%u now (they were %ux%u): %s. Frame generation starts afresh from this frame.",
                            ew, eh, ext_w_was, ext_h_was,
                            (meta.flags & MGPU_LINK_MV_FITTED) ? "resampled on the game's card to the size this program was started with"
                                                               : "the size this program was started with");
                    ext_w_was = ew; ext_h_was = eh;
                }
                // A frame shown again: nothing moved. NOT scale 0 - XeFG answers "Invalid argument. Motion vector scale
                // should not be 0" and generates nothing (MFG Unlock's XeMFG log, 2026-12-03). A thousandth instead:
                // the vectors of the last frame times that are far below a hundredth of a pixel.
                const float kStill = 0.001f;
                // frames left out between the frame shown before and this one (see span_shown)
                float span_k = 1.0f;
                bool span_cut = false;
                if (fresh && has_in && span_have && (meta.flags & MGPU_LINK_HAS_SPAN) != 0u)
                {
                    const unsigned between = static_cast<uint16_t>(meta.span_total16 - span_shown);   // game frames from that frame to this
                    unsigned told = static_cast<unsigned>(meta.elapsed + 0.5f);                       // game frames the vectors span
                    if (told < 1u) told = 1u;
                    if (static_cast<uint16_t>(meta.cut_total16 - cut_shown) != 0u && meta.reset == 0u) span_cut = true;
                    else if (between > told)
                    {
                        if (between <= 8u) { span_k = static_cast<float>(between) / static_cast<float>(told); ++span_stretched; }
                        else span_cut = true;
                    }
                    if (span_cut) ++span_resets;
                }
                const bool moved = fresh && has_in;   // not: the same frame again, a frame without the game's vectors (see A MENU)
                const float sx = moved ? meta.mv_scale_x * span_k * static_cast<float>(fw) / static_cast<float>(ew) : kStill;
                const float sy = moved ? meta.mv_scale_y * span_k * static_cast<float>(fh) / static_cast<float>(eh) : kStill;
                params->Set(NVSDK_NGX_Parameter_MV_Scale_X, sx);
                params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, sy);
                const bool reset_now = fresh && (still_reset || (has_in && (meta.reset || ext_new || span_cut)));
                params->Set(NVSDK_NGX_Parameter_Reset, reset_now ? 1 : 0);
                if (reset_now) ++resets;
                if (find.ok && g_hud_find && fresh && has_in)
                {   // THE HUD, FOUND BY WHAT STAYS ON THE SCREEN: this frame is looked at, and what was found so far is told.
                    // Not looked at while its result would not be used (2026-12-09: it was, every frame): the game's own
                    // HUD-less frame or layer is in use, or the relay's DLSS 5 makes the frame. The marks stay as they
                    // are; the first frame after such a stretch is not judged (find_last).
                    if (hl_now || ui_now) g_find_state = 4;
                    else if (nr_now) g_find_state = 6;
                    else
                    {
                        const double fs = find.share();
                        if (fs >= 0.0) g_find_share = fs;
                        // judged only when the vectors lead from the very frame detect saw last: no frame left out, no cut
                        const bool judge = find.have_prev && find_last + 1ull == find_fresh && !reset_now && span_k == 1.0f;
                        find.detect(list.get(), k, sx / static_cast<float>(fw), sy / static_cast<float>(fh), judge);
                        find_last = find_fresh;
                        if (judge) ++g_find_judged_n;
                        if (fs >= 0.30) g_find_state = 3;
                        else if (fs > 0.0002) { find_now = true; g_find_state = 2; ++g_find_used_n; }
                        else g_find_state = 1;
                    }
                }
                // The game's camera for this frame, if it leads from the frame this program showed before it (see
                // CamSetConstants): the add-on that turns this call into frame generation inputs calls Streamline's
                // slSetConstants from inside it, on this thread.
                if (fresh && has_in && g_cam_state == 2)
                {
                    if (meta.cam_ok == 0u) ++g_cam_frames_none;
                    else if (meta.cam_prev != cam_shown || reset_now) ++g_cam_frames_gap;
                    else if (g_cam_enable)
                    {
                        g_cam_meta = meta;
                        g_cam_jit_sx = static_cast<float>(fw) / static_cast<float>(ew);
                        g_cam_jit_sy = static_cast<float>(fh) / static_cast<float>(eh);
                        g_cam_use = 1;
                        ++g_cam_frames_game;
                    }
                }
                g_hl_tag_res = !hl.ok ? nullptr : (ui_now ? hl.uio.get() : hl.hlo.get());
                g_hl_tag_type = ui_now ? 23u : 2u;
                g_hl_tag_fmt = ui_now ? static_cast<unsigned>(DXGI_FORMAT_R16G16B16A16_UNORM) : hdr->color_fmt;
                g_hl_tag_on = (hl_now || ui_now) ? 1 : 0;   // see THE HUD-LESS FRAME / THE UI LAYER: the add-on's tags get one more
                g_hl_tag2_res = (edge_now && !ui_now) ? hl.uio.get() : nullptr;   // see HUD EDGES: and one more
                {
                    static int edge_was = -1;
                    const int e = edge_now ? g_hud_edge : 0;
                    if (fresh && e != edge_was)
                    {
                        static unsigned edge_lines = 0;
                        if (edge_lines < 40u)
                        {
                            ++edge_lines;
                            if (e > 0) Log("HUD edges: the HUD widened by %d pixels (in blocks of 4: %u) is told as UI colour and alpha beside the HUD-less colour", e, (static_cast<unsigned>(e) + 3u) / 4u * 4u);
                            else Log("HUD edges: off now");
                        }
                        edge_was = e;
                    }
                }
                if (find_now)
                {   // THE HUD, FOUND BY WHAT STAYS ON THE SCREEN: UI colour and alpha, made at the frame's end (compose)
                    g_hl_tag_res = find.uio.get();
                    g_hl_tag2_res = nullptr;
                    g_hl_tag_type = 23u;
                    g_hl_tag_fmt = static_cast<unsigned>(DXGI_FORMAT_R16G16B16A16_UNORM);
                    g_hl_tag_on = 1;
                }
                const NVSDK_NGX_Result r = evaluate(list.get(), dlss, params, nullptr);
                g_cam_use = 0;
                g_hl_tag_on = 0;
                g_hl_tag2_res = nullptr;
                // see AFTER TONE MAP: step 2 and step 1, after the stand-in so that the add-on has this frame's guides
                const bool tm_on = g_tm && g_tm_state == 2;
                if (tm_on != tm_was)
                {
                    tm_was = tm_on;
                    Log("After Tone Map hand-over %s (frames through it so far %llu)", tm_on ? "ON" : "off", tm_frames);
                }
                if (nr_now)
                {   // see AT THE FRAME'S SIZE: the add-on's pass after the upscaler runs inside the first of these calls
                    nr.up(list.get(), hl_now ? 18u : k, g_nr_white);
                    D3D12_RESOURCE_BARRIER leave[] = {
                        Transition(nr.lin.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                        Transition(dummy_out.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE) };
                    list->ResourceBarrier(2, leave);
                    D3D12_RESOURCE_BARRIER read[] = {
                        Transition(nr.lin.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kRead),
                        Transition(dummy_out.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kRead) };
                    list->ResourceBarrier(2, read);
                    dummy_read = true;
                }
                if (nr_now && tm_on && NVSDK_NGX_SUCCEED(r))
                {
                    tm.first_frames(tm_frames);
                    nr.mid(list.get(), k, g_nr_white);
                    const D3D12_RESOURCE_BARRIER aside = Transition(nr.pqb.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    list->ResourceBarrier(1, &aside);
                    tm.arm(list.get(), nr.heap->GetGPUDescriptorHandleForHeapStart());
                    const D3D12_RESOURCE_BARRIER give = Transition(nr.pq.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
                    list->ResourceBarrier(1, &give);     // the add-on's pass after tone mapping runs inside this call
                    const D3D12_RESOURCE_BARRIER back = Transition(nr.pqb.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kRead);
                    list->ResourceBarrier(1, &back);
                    tm_shown = true;
                    ++tm_frames;
                }
                if (fresh)
                {
                    cam_shown = meta.frame;
                    span_shown = meta.span_total16; cut_shown = meta.cut_total16;
                    span_have = (meta.flags & MGPU_LINK_HAS_SPAN) != 0u;
                    still_reset = false;
                    if (still) ++still_frames;
                }
                if (NVSDK_NGX_SUCCEED(r)) ++evaluated;
                else if (++eval_failed <= 3ull) Log("stand-in DLSS SR evaluate failed 0x%08lX (frame %llu)", static_cast<unsigned long>(r), meta.frame);
                if (evaluated + eval_failed == 1ull)
                    Log("first frame with frame generation inputs: vector scale %.3f, %.3f at %ux%u (the add-on's %.3f, %.3f at %ux%u), reset %u",
                        sx, sy, fw, fh, meta.mv_scale_x, meta.mv_scale_y, ew, eh, meta.reset);
            }
            Ptr<ID3D12Resource> backbuffer;
            Check(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(backbuffer.put())), "back buffer");
            // SDR GAME, HDR OUT: the two levels from the panel's one slider as it is now
            float sdr_white = 200.0f, sdr_peak = 600.0f;
            SdrHdrLevels(&sdr_white, &sdr_peak);
            float sdr_expo = 1.5f, sdr_sat = 1.0f, sdr_dark = 0.0f;
            SdrHdrTune(&sdr_expo, &sdr_sat, &sdr_dark);
            const D3D12_RESOURCE_BARRIER bb_in = Transition(backbuffer.get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1, &bb_in);
            if (nr_shown)
            {   // step 3: the frame with the add-on's change, and that to the back buffer
                nr.out(list.get(), hl_now ? 18u : k, g_nr_white, tm_shown);
                if (hl_now)
                {   // see THE HUD-LESS FRAME: hlo = DLSS 5's picture, the frame shown = that with the frame's HUD on it
                    D3D12_RESOURCE_BARRIER u = {};
                    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    u.UAV.pResource = nr.fin.get();
                    list->ResourceBarrier(1, &u);
                    hl.comp(list.get(), k);
                    list->ResourceBarrier(1, &u);
                }
                D3D12_RESOURCE_BARRIER a[] = {
                    Transition(nr.fin.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                    Transition(nr.pic.get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                    Transition(nr.base.get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                    Transition(nr.lin.get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                    Transition(nr.pq.get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                    Transition(nr.pqb.get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) };
                list->ResourceBarrier(tm_shown ? 6u : 4u, a);
                if (sdrhdr.on)
                {   // SDR GAME, HDR OUT: from the relay's finished frame
                    const D3D12_RESOURCE_BARRIER r0 = Transition(nr.fin.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    list->ResourceBarrier(1, &r0);
                    sdrhdr.run(list.get(), 4u, sdr_white, sdr_peak, sdr_expo, sdr_sat, sdr_dark);
                    const D3D12_RESOURCE_BARRIER r1 = Transition(nr.fin.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    list->ResourceBarrier(1, &r1);
                    list->CopyResource(backbuffer.get(), sdrhdr.out.get());
                }
                else list->CopyResource(backbuffer.get(), nr.fin.get());
                const D3D12_RESOURCE_BARRIER b = Transition(nr.fin.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                list->ResourceBarrier(1, &b);
            }
            else if (sdrhdr.on)
            {   // SDR GAME, HDR OUT: the frame as an HDR10 signal, and that to the back buffer
                sdrhdr.run(list.get(), k, sdr_white, sdr_peak, sdr_expo, sdr_sat, sdr_dark);
                list->CopyResource(backbuffer.get(), sdrhdr.out.get());
            }
            else list->CopyResource(backbuffer.get(), s_col[k].get());
            if (find_now)
            {
                find.compose(list.get(), sdrhdr.on ? 12u : k);   // the colour the back buffer got
                if (find.show.get() != nullptr)
                {   // a test (HostHudFindShow): the back buffer gets the picture with the found HUD tinted instead.
                    // (2026-12-09: the tint was first put into the UI colour told to frame generation - nothing of it
                    // was seen: frame generation does not paint that colour, it takes it as a hint.)
                    find.compose_show(list.get(), sdrhdr.on ? 12u : k, (sdrhdr.on || hdr->color_space != 1u) ? 0.58f : 1.0f);
                    list->CopyResource(backbuffer.get(), find.show.get());
                }
            }
            if (edge_now && hl.show_ok) list->CopyResource(backbuffer.get(), hl.showt.get());   // the HUD EDGES test (HostHudEdgeShow)
            osd.record(list.get(), backbuffer.get(), width, height, hdr->osd_corner, k);
            D3D12_RESOURCE_BARRIER end[] = {
                Transition(backbuffer.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
                Transition(s_col[k].get(), kColRead, D3D12_RESOURCE_STATE_COMMON) };
            list->ResourceBarrier(2, end);
            if (hl_in)
            {   // see THE HUD-LESS FRAME: h<k> back as the add-on writes it
                const D3D12_RESOURCE_BARRIER hb = Transition(s_hl[k].get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                list->ResourceBarrier(1, &hb);
            }
            Check(list->Close(), "close frame list");
            // The set is complete when the add-on's fence reaches n: this queue waits for that ON THE GPU.
            queue->Wait(link_fence.get(), last);
            queue->ExecuteCommandLists(1, lists);
            if (!visible && ((!overlay_open && !away) || g_panel))
            {
                ShowWindow(g_window, SW_SHOWNOACTIVATE);
                SetWindowPos(g_window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                Mark("the window shown");
                visible = true;
                ++shows;
            }
            else if (visible && (presented % 240ull) == 0ull)
            {
                SetWindowPos(g_window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                Mark("the window put on top again (every 240 frames)");
            }
            {
                UINT c = 0;
                if (SUCCEEDED(swapchain->GetLastPresentCount(&c)))
                {
                    if (count_have)
                    {
                        const UINT d = c - count_prev;
                        if (d >= 1u && d <= 8u) { mult_ema = mult_ema * 0.9 + static_cast<double>(d) * 0.1; st_mult.add(static_cast<double>(d)); }
                        if (fresh && t_prev_call != 0 && d >= 1u && d <= 8u)
                        {   // between two frames of the game (not a frame shown again)
                            if (d == mult_run_d) { if (mult_run_n < 100000u) ++mult_run_n; } else { mult_run_d = d; mult_run_n = 1u; }
                            if (mult_run_n >= 45u) mult_steady = d;
                            // generated frames that slipped into the next frame's time show as one fewer, then one more
                            if (mult_steady != 0u) { if (d > mult_steady) ++even_more; else if (d < mult_steady) ++even_less; }
                        }
                    }
                    else count_osd = c;
                    count_prev = c;
                    count_have = true;
                }
            }
            // see NEVER FASTER THAN THE DISPLAY
            if (!g_even_enable) g_even_state = 3;
            else if (fresh && with_fg && refresh_hz != 0u && mult_steady != 0u)
            {
                double ceiling = g_even_fps100 > 0 ? static_cast<double>(g_even_fps100) / 100.0 : static_cast<double>(refresh_hz) * 59.0 / 60.0;
                if (ceiling > static_cast<double>(refresh_hz)) ceiling = static_cast<double>(refresh_hz);
                if (ceiling < 10.0) ceiling = 10.0;
                g_even_ceiling = ceiling;
                const double min_ms = static_cast<double>(mult_steady) * 1000.0 / ceiling;
                // the game's period: the rate it is held at, else what was measured here
                const unsigned held100 = hdr->lock_now_fps100;
                const double game_ms = held100 != 0u ? 100000.0 / static_cast<double>(held100) : period_ema_ms;
                const bool room = game_ms >= min_ms + 0.1;
                g_even_min_ms = min_ms; g_even_room_fps = 1000.0 / (min_ms + 0.1);
                g_even_state = room ? 1 : 2;
                ++even_frames;
                if (t_prev_call != 0)
                {
                    const long long t_now = Qpc();
                    const double since = ms(t_prev_call, t_now);
                    if (since < min_ms)
                    {
                        ++even_early;
                        double need = min_ms - since;
                        if (!room) ++even_no_room;
                        else
                        {
                            // more than the longest wait too soon (two frames in a row after a stall): the longest wait, no more
                            if (need > kEvenMaxMs) { need = kEvenMaxMs; ++even_over; }
                            const long long target = t_now + static_cast<long long>(need * qpf / 1000.0);
                            if (need > 1.2)
                            {   // the timer to within a millisecond, the rest on the counter
                                if (even_timer == nullptr)
                                {
                                    even_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
                                    if (even_timer == nullptr) even_timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
                                }
                                LARGE_INTEGER due = {};
                                due.QuadPart = -static_cast<long long>((need - 1.0) * 10000.0);
                                if (even_timer != nullptr && SetWaitableTimer(even_timer, &due, 0, nullptr, nullptr, FALSE))
                                    (void)WaitForSingleObject(even_timer, 20);
                            }
                            while (Qpc() < target) YieldProcessor();
                            ++even_held; even_sum += need; if (need > even_max) even_max = need;
                        }
                    }
                }
            }
            else if (fresh) g_even_state = 0;
            const long long t_call = Qpc();
            if (fresh && t_prev_call != 0)
            {
                const double p = ms(t_prev_call, t_call);
                if (p > 3.0 && p < 100.0) period_ema_ms = period_ema_ms * 0.9 + p * 0.1;
            }
            t_prev_call = fresh ? t_call : 0;   // a frame shown again is no measure of the game's rate
            t_prev_any = t_call;
            const bool vsync_now = g_vsync;
            if (vsync_now != vsync_was) { vsync_was = vsync_now; Log("V-Sync %s (the panel): Present with sync interval %d", vsync_now ? "ON" : "off", vsync_now ? 1 : 0); }
            const HRESULT shown = vsync_now ? swapchain->Present(1, 0) : swapchain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
            const long long t_ret = Qpc();
            if (FAILED(shown))
            {
                Log("Present failed 0x%08lX (removed reason 0x%08lX)", static_cast<unsigned long>(shown),
                    static_cast<unsigned long>(device->GetDeviceRemovedReason()));
                if (shown == DXGI_ERROR_DEVICE_REMOVED || shown == DXGI_ERROR_DEVICE_RESET) Fail("the device was removed", shown);
            }
            else ++presented;
            if (!wait_gpu(1000))
            {   // see THE GPU IS WAITED FOR UNTIL IT IS DONE
                ++slow_gpu;
                const bool done = gpu_rest(20000);
                if (slow_gpu <= 20u || !done)
                    Log("the GPU took %.0f ms for frame %llu%s", ms(t_ret, Qpc()), meta.frame, done ? "; waited for it" : " and is still not done");
                if (!done) Fail("the GPU does not finish a frame");
            }
            if (hl_dump_at != 0ull)
            {   // see THE HUD-LESS FRAME: written beside this program, with what they are, for a look at why they differ
                const UINT dw = hl_dump_fp.Footprint.Width, dh = hl_dump_fp.Footprint.Height, pitch = hl_dump_fp.Footprint.RowPitch;
                const wchar_t *names[2] = { L"hudless_frame.bin", L"hudless_hl.bin" };
                const uint32_t *px[2] = {};
                void *mp[2] = {};
                for (int i = 0; i < 2; ++i)
                    if (SUCCEEDED(hl_dump_rb[i]->Map(0, nullptr, &mp[i]))) px[i] = static_cast<const uint32_t *>(mp[i]);
                double sum[2][4] = {}, adiff[3] = {};
                unsigned long long same = 0, lit[2] = {}, n = 0;
                unsigned mx[2][3] = {};
                if (px[0] != nullptr && px[1] != nullptr)
                {
                    for (int i = 0; i < 2; ++i)
                    {
                        const std::wstring path = SelfFolder() + names[i];
                        if (FILE *f = _wfsopen(path.c_str(), L"wb", _SH_DENYNO))
                        {
                            const uint32_t head[4] = { dw, dh, static_cast<uint32_t>(hdr->color_fmt), static_cast<uint32_t>(hdr->color_space) };
                            fwrite(head, 4, 4, f);
                            for (UINT y = 0; y < dh; ++y) fwrite(reinterpret_cast<const unsigned char *>(px[i]) + static_cast<size_t>(y) * pitch, 4, dw, f);
                            fclose(f);
                        }
                    }
                    for (UINT y = 0; y < dh; y += 2)
                        for (UINT x = 0; x < dw; x += 2)
                        {
                            uint32_t v[2];
                            for (int i = 0; i < 2; ++i)
                            {
                                v[i] = *reinterpret_cast<const uint32_t *>(reinterpret_cast<const unsigned char *>(px[i]) + static_cast<size_t>(y) * pitch + x * 4u);
                                const unsigned c[4] = { v[i] & 1023u, (v[i] >> 10) & 1023u, (v[i] >> 20) & 1023u, v[i] >> 30 };
                                for (int j = 0; j < 4; ++j) sum[i][j] += c[j];
                                for (int j = 0; j < 3; ++j) if (c[j] > mx[i][j]) mx[i][j] = c[j];
                                if (c[0] + c[1] + c[2] > 30u) ++lit[i];
                            }
                            if ((v[0] & 0x3FFFFFFFu) == (v[1] & 0x3FFFFFFFu)) ++same;
                            for (int j = 0; j < 3; ++j)
                            {
                                const int a = static_cast<int>((v[0] >> (10 * j)) & 1023u), b = static_cast<int>((v[1] >> (10 * j)) & 1023u);
                                adiff[j] += a > b ? a - b : b - a;
                            }
                            ++n;
                        }
                }
                for (int i = 0; i < 2; ++i) if (mp[i] != nullptr) { D3D12_RANGE none = { 0, 0 }; hl_dump_rb[i]->Unmap(0, &none); }
                if (n != 0ull)
                    Log("the HUD-less frame: PrintScreen - frame %llu written as hudless_frame.bin and hudless_hl.bin (%ux%u, 10-bit codes) | "
                        "the frame: mean R %.1f G %.1f B %.1f A %.2f, max %u %u %u, lit %.1f%% | the HUD-less frame: mean R %.1f G %.1f B %.1f A %.2f, "
                        "max %u %u %u, lit %.1f%% | equal pixels %.1f%%, mean difference R %.1f G %.1f B %.1f (of 1023)",
                        hl_dump_at, dw, dh, sum[0][0] / n, sum[0][1] / n, sum[0][2] / n, sum[0][3] / n, mx[0][0], mx[0][1], mx[0][2],
                        100.0 * lit[0] / n, sum[1][0] / n, sum[1][1] / n, sum[1][2] / n, sum[1][3] / n, mx[1][0], mx[1][1], mx[1][2],
                        100.0 * lit[1] / n, 100.0 * same / n, adiff[0] / n, adiff[1] / n, adiff[2] / n);
                else Log("the HUD-less frame: PrintScreen - the two pictures could not be read back");
                hl_dump_at = 0ull;
                g_hl_dump_req = 0;
            }
            const long long t_done = Qpc();
            if (fresh && meta.qpc_submit != 0)
            {
                st_in.add(ms(meta.qpc_submit, meta.qpc_record));
                st_rec.add(ms(meta.qpc_record, meta.qpc_publish));
                st_wake.add(ms(meta.qpc_publish, t_wake));
                st_call.add(ms(t_wake, t_call));
                st_total.add(ms(meta.qpc_submit, t_call));
                const double c_ms = ms(meta.qpc_submit, t_call);
                if (c_ms > 0.0 && c_ms < 500.0) call_ema_ms = call_ema_ms < 0.0 ? c_ms : call_ema_ms * 0.9 + c_ms * 0.1;
                st_done.add(ms(meta.qpc_submit, t_done));
                const double d_ms = ms(meta.qpc_submit, t_done);
                if (d_ms > 0.0 && d_ms < 500.0) done_ema_ms = done_ema_ms < 0.0 ? d_ms : done_ema_ms * 0.9 + d_ms * 0.1;
            }
            st_present.add(ms(t_call, t_ret));
            hdr->host_presented = presented;
            hdr->host_skipped = skipped;

            // A stand-in the driver refuses at the evaluate: once, the full-size one instead.
            if (with_fg && eval_failed == 3ull && evaluated == 0ull && !standin_full)
            {
                Log("the native-size stand-in is refused at the evaluate: making the full-size one");
                fg_ok = make_standin(true);
                if (!fg_ok) { hdr->host_state = 2u; Log("NO stand-in DLSS SR from here on: frames are shown as they come"); }
                else if (g_nr_state == 1) { nr.attach(device.get(), dummy_out.get()); dummy_read = false; }   // its output is a new texture
            }
        }

        if (t_refresh == 0 || ms(t_refresh, t_wake) >= 3000.0)
        {
            t_refresh = t_wake;
            const unsigned hz = display_hz();
            if (hz != 0u && hz != refresh_hz) { Log("display: %u Hz", hz); refresh_hz = hz; }
        }
        g_tab_refresh = refresh_hz; g_tab_mult = mult_steady;
        {   // THE HUD REGION IN TILES: the add-on follows the set while the switch is on and this side has measured
            // within the last second (no measurement - frame generation off, a menu without the HUD's frame - and
            // the region crosses whole again, so the first measurement afterwards is of a whole one)
            // SDR GAME, HDR OUT (2026-12-09): the game's HUD-less frame or layer is not used there, yet the add-on went
            // on carrying it whole (32 MiB a frame at 4K, for nothing). Asked for in NO tile, the add-on carries only
            // the sixteenth it looks through in turn. (HostHudWhole does not hold here: nothing is done with it.)
            const bool idle = sdrhdr.on && hl.ok && hl.ttotal != 0u;
            if (idle)
            {
                for (UINT wd = 0; wd < MGPU_LINK_TILE_WORDS; ++wd)
                    if (hdr->hl_tile_bits[wd] != 0u) hdr->hl_tile_bits[wd] = 0u;
                g_tile_act = 0u;
            }
            const bool want = idle || (g_hl_tiles && hl.ok && hl.ttotal != 0u && t_tile_meas != 0 && ms(t_tile_meas, t_wake) < 1000.0);
            if ((hdr->hl_tile_on != 0u) != want)
            {
                hdr->hl_tile_on = want ? 1u : 0u;
                if (tile_lines < 40u)
                {
                    ++tile_lines;
                    if (idle) Log("the HUD region in tiles: ON with no tile asked for - SDR game, HDR out does not use the game's HUD "
                                  "picture; the add-on carries a sixteenth of the %u tiles in turn (a whole region is %.1f MiB)",
                                  hl.ttotal, g_tile_whole / 1048576.0);
                    else if (want) Log("the HUD region in tiles: ON - %u of %u tiles hold HUD; the add-on carries those and a sixteenth of the "
                                  "others in turn (a whole region is %.1f MiB)", g_tile_act, hl.ttotal, g_tile_whole / 1048576.0);
                    else Log("the HUD region in tiles: off - the region crosses whole (%s)",
                             !g_hl_tiles ? "HostHudWhole in the file" : "nothing measured for a second: no HUD frame came, or frame generation is off");
                }
            }
            g_tile_state = !g_hl_tiles ? 0u : (hl.ok && hl.ttotal == 0u ? 3u : (want ? 2u : 1u));
            g_tile_bytes = hdr->hl_tile_bytes;
            if (want && (t_tile_log == 0 || ms(t_tile_log, t_wake) > 30000.0))
            {
                if (t_tile_log != 0)
                    Log("the HUD region in tiles: %u of %u tiles hold HUD; the add-on's newest frame carried %.2f MiB in %u piece(s) "
                        "instead of %.1f MiB; %u frame(s) in tiles so far", g_tile_act, hl.ttotal, hdr->hl_tile_bytes / 1048576.0,
                        static_cast<unsigned>(hdr->hl_tile_rects), g_tile_whole / 1048576.0, static_cast<unsigned>(hdr->hl_tile_frames));
                t_tile_log = t_wake;
            }
        }
        if (hdr->lock_mode == 2u && refresh_hz != 0u && mult_steady != 0u)
        {
            // see AUTOMATIC AND A MULTIPLIER THAT CLIMBS
            if (mult_steady != auto_mult_prev)
            {
                if (auto_mult_prev != 0u && mult_steady > auto_mult_prev && auto_rest == 0 &&
                    t_auto_lowered != 0 && ms(t_auto_lowered, t_wake) < 20000.0)
                {
                    auto_rest = auto_tried_again ? 2 : 1;
                    Log("game frame rate (automatic): the multiplier rose again (x%u -> x%u) %.1f s after the game was lowered for the rise "
                        "before it - a dynamic multiplier. Automatic rests%s: the game is not held, the output stays under the display's "
                        "rate by \"not above the display's rate\".", auto_mult_prev, mult_steady, ms(t_auto_lowered, t_wake) / 1000.0,
                        auto_rest == 2 ? " until the mode is changed" : " (tried again after a minute without a change)");
                }
                auto_mult_prev = mult_steady;
                t_auto_mult = t_wake;
            }
            if (auto_rest == 1 && t_auto_mult != 0 && ms(t_auto_mult, t_wake) > 60000.0)
            {
                auto_rest = 0; auto_tried_again = true; t_auto_lowered = 0;
                Log("game frame rate (automatic): a minute without a change of the multiplier - automatic is tried again");
            }
            const int want100 = auto_rest != 0 ? 48000
                              : static_cast<int>(static_cast<double>(refresh_hz) / 1.04 / static_cast<double>(mult_steady) * 100.0 + 0.5);
            if (want100 >= 1000 && want100 <= 48000 && want100 != auto_sent100)
            {
                if (auto_rest == 0 && auto_sent100 != 0 && want100 < auto_sent100) t_auto_lowered = t_wake;   // lowered for a rise
                auto_sent100 = want100;
                SendSetting(MGPU_LINK_SET_LOCK_AUTO, want100);
                if (auto_rest == 0)
                    Log("game frame rate (automatic): %u Hz / 1.04 / %u frame(s) on the display per game frame = %.2f fps, sent to the add-on",
                        refresh_hz, mult_steady, want100 / 100.0);
            }
        }
        else if (hdr->lock_mode != 2u)
        {
            auto_sent100 = 0;   // said again when automatic comes back
            auto_rest = 0; auto_tried_again = false; auto_mult_prev = 0; t_auto_lowered = 0;   // and it follows the multiplier again
        }
        g_tab_auto_rest = hdr->lock_mode == 2u && auto_rest != 0;
        if (g_menu_hold_dirty)
        {
            g_menu_hold_dirty = false;
            SendSetting(MGPU_LINK_SET_MENU_HOLD, g_menu_hold * 100);
            Log("menu: the game is %s, sent to the add-on", g_menu_hold == 0 ? "not held" : "held at 180 fps at most");
        }
        if (refresh_hz != 0u)
        {   // the rate a menu is held at (the add-on lets go of the locked rate where the game hands over no vectors)
            const int menu100 = static_cast<int>(static_cast<double>(refresh_hz) / 1.04 * 100.0 + 0.5);
            if (menu100 >= 1000 && menu100 <= 48000 && menu100 != menu_sent100)
            {
                menu_sent100 = menu100;
                SendSetting(MGPU_LINK_SET_MENU_FPS, menu100);
                Log("menu frame rate: %u Hz / 1.04 = %.2f fps, sent to the add-on", refresh_hz, menu100 / 100.0);
            }
        }
        {
            CURSORINFO ci = {};
            ci.cbSize = sizeof ci;
            if (GetCursorInfo(&ci))
            {
                {   // "at the start the pointer jumps to the top left corner" (2026-12-05): when, and what stood around it
                    static POINT ptr_last = {};
                    static bool ptr_have = false;
                    static unsigned ptr_said = 0u;
                    const POINT pp = ci.ptScreenPos;
                    if (ptr_have && ptr_said < 30u && pp.x <= 1 && pp.y <= 1 && (ptr_last.x > 40 || ptr_last.y > 40))
                    {
                        ++ptr_said;
                        RECT clip = {};
                        GetClipCursor(&clip);
                        Log("pointer: JUMPED to the top left corner (%ld,%ld) from (%ld,%ld) | %s | in front: %s | held to (%ld,%ld)-(%ld,%ld) | "
                            "this window %s, panel %s, frames shown %llu",
                            pp.x, pp.y, ptr_last.x, ptr_last.y, (ci.flags & CURSOR_SHOWING) ? "shown" : "hidden",
                            front == 1 ? "the game" : (front == 2 ? "this program" : (front == 3 ? "another program" : "nothing")),
                            clip.left, clip.top, clip.right, clip.bottom, visible ? "visible" : "hidden", g_panel ? "open" : "closed", presented);
                    }
                    ptr_last = pp; ptr_have = true;
                }
                const int showing = (ci.flags & CURSOR_SHOWING) ? 1 : 0;
                if (showing != cursor_was)
                {
                    if (cursor_was >= 0 && cursor_lines < 400u)
                    {
                        ++cursor_lines;
                        char under[64] = "";
                        const HWND uw = WindowFromPoint(ci.ptScreenPos);
                        DWORD upid = 0;
                        if (uw != nullptr) { GetClassNameA(uw, under, sizeof under); GetWindowThreadProcessId(uw, &upid); }
                        Log("pointer: %s (%s) at (%ld,%ld) | %.0f ms after %s | in front: %s | window under it: class %s of %s | this window %s, panel %s",
                            showing ? "SHOWN" : "hidden",
                            ci.hCursor == nullptr ? "no picture" : (ci.hCursor == LoadCursorW(nullptr, IDC_ARROW) ? "the arrow" : "another picture"),
                            ci.ptScreenPos.x, ci.ptScreenPos.y,
                            g_evt_qpc != 0 ? ms(g_evt_qpc, t_wake) : -1.0, g_evt,
                            front == 1 ? "the game" : (front == 2 ? "this program" : (front == 3 ? "another program" : "nothing")),
                            under, upid == game_pid ? "the game" : (upid == self_pid ? "this program" : "another program"),
                            visible ? "visible" : "hidden", g_panel ? "open" : "closed");
                    }
                    cursor_was = showing;
                }
            }
        }
        if (ms(t_stat, t_wake) >= 1000.0)
        {   // THE STATE, FOR THE PANEL
            const double secs = ms(t_stat, t_wake) / 1000.0;
            const double fg = static_cast<double>(presented - stat_presented) / secs;
            double fo = fg;
            if (count_have && stat_count_have) fo = static_cast<double>(static_cast<UINT>(count_prev - stat_count)) / secs;
            if (fo > 4000.0 || fo < fg * 0.5) fo = fg;   // the first count after a new swap chain
            g_stat_fps_game = fg; g_stat_fps_out = fo;
            stat_presented = presented; stat_count = count_prev; stat_count_have = count_have; t_stat = t_wake;
        }
        if (!osd.ok) osd_start();
        if (osd.ok && ms(t_osd, t_wake) >= 500.0)
        {
            osd.set_scale(hdr->osd_scale10 ? hdr->osd_scale10 : 20u);
            const double secs = ms(t_osd, t_wake) / 1000.0;
            const double fps_game = static_cast<double>(presented - osd_presented) / secs;
            double fps_out = fps_game;
            if (count_have) { fps_out = static_cast<double>(count_prev - count_osd) / secs; count_osd = count_prev; }
            osd_presented = presented;
            t_osd = t_wake;
            // PC latency as the add-on showed it: simulation start -> the game's present call (the driver's report)
            // + from there to the real frame being shown. The real frame is ready when this card has finished what
            // this program and the add-ons at its Present put on it (an add-on's DLSS 5 runs there); with generated
            // frames in front of it, it is shown (mult - 1) / mult of a frame later.
            const double mult = mult_ema < 1.0 ? 1.0 : mult_ema;
            const double hold_ms = period_ema_ms * (mult - 1.0) / mult;
            const int rl = hdr->render_lat_us, pre = hdr->pre_lat_us;
            wchar_t text[256] = L"", line[96];
            const unsigned f = hdr->osd_flags;
            const double ft = fps_out > 0.5 ? 1000.0 / fps_out : 0.0;
            if ((f & MGPU_LINK_OSD_FPS) && (f & MGPU_LINK_OSD_FRAMETIME)) { _snwprintf_s(line, 96, _TRUNCATE, L"%.0f fps  %.1f ms\n", fps_out, ft); wcscat_s(text, line); }
            else if (f & MGPU_LINK_OSD_FPS) { _snwprintf_s(line, 96, _TRUNCATE, L"%.0f fps\n", fps_out); wcscat_s(text, line); }
            else if (f & MGPU_LINK_OSD_FRAMETIME) { _snwprintf_s(line, 96, _TRUNCATE, L"%.1f ms\n", ft); wcscat_s(text, line); }
            if (f & MGPU_LINK_OSD_GAMEFPS) { _snwprintf_s(line, 96, _TRUNCATE, L"game %.1f fps\n", fps_game); wcscat_s(text, line); }
            if (f & MGPU_LINK_OSD_LATENCY)
            {
                if (rl >= 0 && pre >= 0 && done_ema_ms >= 0.0)
                    _snwprintf_s(line, 96, _TRUNCATE, L"latency %.1f ms (PC %.1f ms)", rl / 1000.0, pre / 1000.0 + done_ema_ms + hold_ms);
                else if (rl >= 0) _snwprintf_s(line, 96, _TRUNCATE, L"latency %.1f ms (PC n/a)", rl / 1000.0);
                else _snwprintf_s(line, 96, _TRUNCATE, L"latency n/a");
                wcscat_s(text, line);
            }
            { const size_t tl = wcslen(text); if (tl > 0 && text[tl - 1] == L'\n') text[tl - 1] = 0; }   // no empty last line
            osd.set_text(text);
        }
        if (ms(t_report, t_wake) >= 5000.0)
        {
            g_log_hold = true;   // see g_log_hold: the report's lines in one write, at its end
            {   // the game's camera for frame generation (CamSetConstants): its state when it changes, then the figures
                static LONG cam_said = 0x7FFFFFFF;
                static bool first_said = false;
                const LONG st = g_cam_state;
                if (st != cam_said && g_cam_wanted)
                {
                    cam_said = st;
                    if (st == 2) Log("camera: Streamline's slSetConstants entry on this side is this program's now%s. The game's camera goes "
                                     "into the frame generation's inputs from the first frame the add-on sends it with.",
                                     g_cam_late ? " (sl.interposer.dll was loaded before this program asked)" : "");
                    else if (st == 1) Log("camera: waiting - no Streamline (sl.interposer.dll) has been loaded on this side. Without it nothing "
                                          "here takes a camera (MFG Unlock: DLSS-G with Add frame generation loads it).");
                    else if (st < 0) Log("camera: could NOT be set up, step %d (1 not a 64-bit DLL, 2 no exports, 3 no slSetConstants, 4 a forwarded "
                                         "entry, 5 no free memory near the DLL, 6 the entry could not be written, 7 ntdll gave no notification). "
                                         "The assumed camera is used, as before.", static_cast<int>(-st));
                }
                if (g_cam_first_have && !first_said)
                {
                    first_said = true;
                    const unsigned char *b = g_cam_first;
                    float f[8] = {}, c2p[16] = {}, jit[2] = {}, sep = 0.f;
                    memcpy(f, b + 424, 16); memcpy(c2p, b + 224, 64); memcpy(jit, b + 352, 8); memcpy(&sep, b + 452, 4);
                    Log("camera: FIRST frame with the game's own camera handed to Streamline: near %.4g far %.4g field of view %.4f rad aspect %.4f | "
                        "clipToPrevClip [0][0] %.6f [1][1] %.6f, row 3 = %.6f %.6f %.6f %.6f (1, 1, 0 0 0 1 = the camera did not move) | jitter "
                        "%.4f, %.4f | depth inverted %u, vectors include the camera's motion %u, 3D vectors %u, orthographic %u, dilated %u, "
                        "jittered %u (0 no, 1 yes, 2 not stated) | depth separation %.3g. As it came from the add-on on this side: near %.4g far %.4g "
                        "field of view %.4f rad aspect %.4f, jitter %.4f, %.4f, the camera never moving. Vector scale to Streamline: %.5f, %.5f "
                        "here (kept: this link's vectors are the ones of the game's DLSS call) | %.5f, %.5f as the game states its own.",
                        f[0], f[1], f[2], f[3], c2p[0], c2p[5], c2p[12], c2p[13], c2p[14], c2p[15], jit[0], jit[1],
                        b[444], b[445], b[446], b[448], b[449], b[450], sep,
                        g_cam_first_was[0], g_cam_first_was[1], g_cam_first_was[2], g_cam_first_was[3], g_cam_first_was[6], g_cam_first_was[7],
                        g_cam_first_was[4], g_cam_first_was[5], g_cam_first_was[8], g_cam_first_was[9]);
                }
                if (st == 2)
                    Log("camera: %s | slSetConstants calls %llu, the game's camera put in %llu (struct not known %llu) | frames: with the game's "
                        "camera %llu, not sent with the frame %llu, not leading from the frame shown before (or a reset) %llu",
                        g_cam_enable ? "on" : "switched off in the panel", g_cam_calls, g_cam_put, g_cam_odd,
                        g_cam_frames_game, g_cam_frames_none, g_cam_frames_gap);
                TagReport();   // see WHAT FRAME GENERATION IS TOLD ON THIS SIDE
                if (hl.ok)
                    Log("the HUD-less frame: %s | sent by the add-on so far %u | used %llu, not used (too much differs) %llu | told to frame "
                        "generation %llu time(s), tags not readable %llu | last measured: %.1f%% of the frame differs from it (the HUD)",
                        !g_hl_enable ? "switched off in the panel" : (g_hl_state == 2 ? "in use" : (g_hl_state == 4 ? "in use (the UI layer)" : (g_hl_state == 3 ? "NOT in use" : "waiting"))),
                        hdr->hl_sent, g_hl_used_n, g_hl_refused_n, g_hl_tagged, g_hl_tag_odd, g_hl_share < 0.0 ? 0.0 : g_hl_share * 100.0);
                if (find.ok && g_hud_find)
                    Log("the HUD found by what stays on the screen: %s | frames judged %llu, told to frame generation %llu | marked now: %.2f%% of the picture",
                        g_find_state == 2 ? "in use" : (g_find_state == 3 ? "NOT in use (too much of the picture)" : (g_find_state == 4 ? "not in use (the game's own is)" :
                        (g_find_state == 6 ? "not in use (the relay's DLSS 5 makes the frame)" : "looking"))),
                        g_find_judged_n, g_find_used_n, g_find_share < 0.0 ? 0.0 : g_find_share * 100.0);
            }
            {   // see NEVER FASTER THAN THE DISPLAY
                g_even_frames_n = even_frames; g_even_early_n = even_early; g_even_held_n = even_held; g_even_dropped_n = even_dropped;
                g_even_mean_ms = even_held != 0u ? even_sum / static_cast<double>(even_held) : 0.0;
                if (g_even_state != even_state_said || even_early != 0u || even_more != 0u || even_less != 0u || even_dropped != 0u)
                {
                    even_state_said = g_even_state;
                    if (g_even_state == 3)
                    {   // see NEVER FASTER THAN THE DISPLAY: taken out; what is left to say is the generated frames that slipped
                        if (even_more != 0u || even_less != 0u)
                            Log("pacing: frames with more than x%u on the display %u, with fewer %u (generated frames that slipped into the next "
                                "frame's time; frame generation's own timing) | V-Sync %s", mult_steady, even_more, even_less, g_vsync ? "on" : "off");
                    }
                    else if (g_even_state == 0) Log("pacing: not yet (frame generation's multiplier or the display's rate is not known)");
                    else
                        Log("pacing: x%u on %u Hz, at most %.1f on the display: frames at least %.3f ms apart (the game at %.2f fps or below) | %s | "
                            "left out, more than %.0f ms too soon %u | of %u frame(s): came "
                            "sooner %u, waited %u (mean %.2f ms, longest %.2f) | of those cut short at %.0f ms %u | not held, no room %u | frames with "
                            "more than x%u on the display %u, with fewer %u (generated frames that slipped into the next frame's time) | V-Sync %s",
                            mult_steady, refresh_hz, g_even_ceiling, g_even_min_ms, g_even_room_fps,
                            g_even_state == 1 ? "holding" : "NOT holding: the game's rate leaves no room", kEvenDropMs, even_dropped,
                            even_frames, even_early, even_held,
                            g_even_mean_ms, even_max, kEvenMaxMs, even_over, even_no_room, mult_steady, even_more, even_less,
                            g_vsync ? "on" : "off");
                }
                even_frames = even_early = even_held = even_over = even_no_room = 0u;
                even_more = even_less = 0u; even_dropped = 0u;
                even_sum = 0.0; even_max = 0.0;
            }
            const double secs = ms(t_report, t_wake) / 1000.0;
            {   // see THE NGX CORE ALREADY HERE FIRST: two copies after all (one loaded after this program's) - said, once each time it changes
                static unsigned copies_was = 1u;
                std::wstring paths;
                const unsigned copies = NgxCopies(&paths);
                g_ngx_copies = copies;
                if (copies != copies_was)
                {
                    copies_was = copies;
                    if (copies > 1u)
                        Log("WARNING: the NGX core is in this process %u times (%ls): frame generation may not see this program's DLSS calls. "
                            "A driver folder left from an earlier install? Reinstalling the NVIDIA driver (clean install) usually leaves one.",
                            copies, paths.c_str());
                    else Log("the NGX core: one copy in this process again (%ls)", paths.c_str());
                }
            }
            Log("%.1f frames/s received and shown (own frames only) | game hand-over -> add-on record %.1f ms (max %.1f) -> published %.1f "
                "-> this program woke %.1f -> its Present call %.1f | hand-over -> Present call %.1f ms (max %.1f) | hand-over -> GPU "
                "finished the frame %.1f ms (max %.1f) | Present call took %.1f ms (max %.1f) | stand-in ok %llu failed %llu resets %llu, without the game's vectors (nothing moving) %llu | "
                "skipped %llu (after one: vectors stretched over the gap %llu time(s), started afresh %llu) | window %s (shown %u, hidden %u) | fake-focus imports patched %u | GPU waits over 1 s %u | frames on "
                "the display per frame of this program %.2f (%s) | driver: render latency %.1f ms, simulation start -> game present "
                "%.1f ms | PC latency as shown = that + hand-over -> GPU finished + %.1f ms behind the generated frames | in front: %s%s%s, "
                "focus given back to the game %u time(s), hidden for another program %u time(s) | panel %s (opened %u time(s), "
                "frames shown again %u; Home heard %u time(s) as hotkey, %u by watching) | ReShade runtimes seen %u",
                static_cast<double>(presented - rep_presented) / secs, st_in.mean(), st_in.max, st_rec.mean(), st_wake.mean(), st_call.mean(),
                st_total.mean(), st_total.max, st_done.mean(), st_done.max, st_present.mean(), st_present.max,
                evaluated, eval_failed, resets, still_frames, skipped, span_stretched, span_resets, visible ? "visible" : "hidden", shows, hides, patched_total, slow_gpu,
                st_mult.mean(), count_have ? "from the swap chain's present count" : "NOT KNOWN: the present count is not readable",
                hdr->render_lat_us / 1000.0, hdr->pre_lat_us / 1000.0,
                period_ema_ms * ((mult_ema < 1.0 ? 1.0 : mult_ema) - 1.0) / (mult_ema < 1.0 ? 1.0 : mult_ema),
                front == 1 ? "the game" : (front == 2 ? "THIS PROGRAM" : (front == 3 ? (front_popup ? "a window of the game's own, class " : "another program, window class ") : "nothing")),
                front == 3 ? front_class : "", "", gave_back, away_hides, g_panel ? "OPEN" : "closed", panel_opens, repeats, keys_hotkey, keys_watched, g_runtimes);
            hdr->host_lat_us = static_cast<int64_t>(st_total.mean() * 1000.0);
            rep_presented = presented;
            t_report = t_wake;
            g_log_hold = false;
            if (g_log) fflush(g_log);
            st_in.clear(); st_rec.clear(); st_wake.clear(); st_call.clear(); st_total.clear(); st_done.clear(); st_present.clear(); st_mult.clear();
        }
    }
    Log("end: presented %llu, skipped %llu, stand-in ok %llu failed %llu", presented, skipped, evaluated, eval_failed);
    if (g_panel) panel_set(false, "this program ends");
    hot_set(false);
    wait_gpu(2000);
    if (dlss != nullptr && release != nullptr) release(dlss);
    hdr->host_state = 0u;
    if (reshade_ok)
    {
        reshade::unregister_overlay("MGPU Link", DrawLinkTab);
        reshade::unregister_event<reshade::addon_event::reshade_open_overlay>(OnOpenOverlay);
        reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(OnDestroyRuntime);
        reshade::unregister_event<reshade::addon_event::init_effect_runtime>(OnInitRuntime);
        reshade::unregister_addon(GetModuleHandleW(nullptr));
    }
    if (g_log) fclose(g_log);
    return 0;
}
