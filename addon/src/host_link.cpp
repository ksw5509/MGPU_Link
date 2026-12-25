// SPDX-License-Identifier: MIT
// MGPU Link (stage 2) - see host_link.hpp. No gpu1_context type in here: D3D12 objects and plain values are handed in.
#include "host_link.hpp"
#include "host_link_proto.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <vector>

#include "diag.hpp"
#include "gpu1_context.hpp"   // dcomp_set_visible: the add-on's own picture, hidden while the host shows the frames
#include "mgpu_ini_parser.hpp"
#include "sl_camera.hpp"      // the game's own camera block (Streamline's sl::Constants), per recorded frame

namespace mgpu::hostlink
{
namespace
{
constexpr unsigned RING = MGPU_LINK_RING;

std::atomic<bool> g_on{false};
std::atomic<int> g_cs{-1};              // the game chain's colour space, -1 = never stated
std::atomic<long long> g_last_pub{0};   // QPC of the last frame that went to the host
std::atomic<long long> g_last_vec{0};   // QPC of the last recorded frame that had the game's vectors (0 = none yet)
std::atomic<int> g_menu_hold_us{0};     // the step the game is held at in a menu (0 = not held; the panel)
std::atomic<int> g_menu_step_us{0};     // the step a menu is held at (0 = not told yet: not held)
std::atomic<int> g_menu_free{-1};        // the game is not held while it hands over no vectors (a menu): -1 not said yet, 0 held, 1 free
std::atomic<int> g_step_us{0};          // the rate lock's step (0 = the game is not held)
std::atomic<int> g_lock_mode{2};        // LinkFpsMode: 0 not held, 1 fixed, 2 automatic
std::atomic<int> g_lock_fps100{3846};   // LinkFps x100: the fixed rate, and automatic's rate until the host has said its own
std::atomic<int> g_lock_auto100{0};     // the output program's figure for automatic, x100; 0 = none yet
std::atomic<int> g_lock_now100{0};      // the rate in force, x100
std::atomic<int> g_overlay{0};          // the game's ReShade overlay is open
std::atomic<int> g_rl_us{-1}, g_pre_us{-1};   // the driver's latency figures for the game's card
unsigned g_osd_flags = 0, g_osd_corner = 0, g_osd_scale10 = 20;   // from mgpu.ini at the arm
std::atomic<int> g_osd_live{-1};        // the panel's values, packed (flags | corner << 8 | scale10 << 16); -1 = none yet
bool g_bridge_hidden = false;           // this module hid the add-on's own picture (bridge thread only)
std::atomic<int> g_own_nr{-1};          // OwnDlss5: 1 the add-on's own DLSS 5 runs, 0 it does not, -1 = the key not read yet
std::atomic<int> g_own_absent{0};       // this session's stream was brought up without DLSS 5 passes: they cannot run
// The output side's panel: what it asked for crosses from the bridge thread (which reads the header) to the game's.
std::atomic<int> g_panel_allow{0};      // this add-on's own open_overlay call is under way
std::atomic<unsigned> g_panel_reqs{0};  // requests to toggle the game side's panel, not yet taken
unsigned g_panel_req_seen = 0, g_set_seen = 0;   // the header's counters as last read (bridge thread)
std::mutex g_set_mx;
std::vector<mgpu_link_set> g_sets;      // settings from the output side's panel, in order

ID3D12Device *g_dev = nullptr;          // borrowed (the neural device)
ID3D12CommandQueue *g_nq = nullptr;     // AddRef'd at bring-up
unsigned g_w = 0, g_h = 0, g_mw = 0, g_mh = 0;
bool g_inv = true;
float g_sx = 1.0f, g_sy = 1.0f, g_sgn = 1.0f;
bool g_up = false;
unsigned g_gen = 0;                     // counts arms: every arm has its own names
unsigned g_held = 0;                    // frames record() waited for vectors and depth before coming up without

ID3D12Resource *g_col[RING] = {}, *g_dep[RING] = {}, *g_mv[RING] = {};
HANDLE g_hcol[RING] = {}, g_hdep[RING] = {}, g_hmv[RING] = {};
ID3D12Resource *g_hl[RING] = {};        // THE HUD-LESS FRAME (h<k>): like c<k>; null = none this session
// THE HUD REGION IN TILES (2026-12-07)
static_assert(HL_TILE_PX == MGPU_LINK_TILE_PX && HL_TILE_WORDS == MGPU_LINK_TILE_WORDS, "the tiles of host_link.hpp and of the protocol");
ID3D12Resource *g_hl_zero = nullptr;    // a texture like h<k> that is never written: nothing, for the UI layer's tiles
std::atomic<unsigned> g_tile_on{0u};    // the output program's word, as record() last read it (the game's thread reads these)
std::atomic<unsigned> g_tile_bits[HL_TILE_WORDS];
std::atomic<int> g_tile_broken{0};      // 1 = a piece of it could not be done here: the region crosses whole for the rest of the run
unsigned long long g_tile_frames = 0;
HANDLE g_hhl[RING] = {};
unsigned long long g_hl_sent = 0, g_hl_refused = 0;
D3D12_RESOURCE_DESC g_dcol{}, g_ddep{}, g_dmv{};
bool g_has_dep = false, g_has_mv = false;
ID3D12Fence *g_fence = nullptr;
HANDLE g_hfence = nullptr, g_map = nullptr, g_ev = nullptr, g_proc = nullptr;
mgpu_link_header *g_hdr = nullptr;

unsigned long long g_n = 0;             // frames published
bool g_pending = false;                 // record() wrote a set that handoff() has not published yet
unsigned g_slot = 0;
unsigned long long g_rec_frame = 0;     // the frame record() filled the pending set for
long long g_qpf = 0;
bool g_first = true;
unsigned long long g_shown_by_bridge = 0, g_mismatch = 0;
unsigned long long g_host_seen = 0;

void say(const char *fmt, ...)
{
    char l[900];
    va_list ap; va_start(ap, fmt);
    const int n = snprintf(l, sizeof l, "[MGPU][LINK] ");
    vsnprintf(l + n, sizeof l - (size_t)n, fmt, ap);
    va_end(ap);
    mgpu::diag::info(l);
}
void complain(const char *fmt, ...)
{
    char l[900];
    va_list ap; va_start(ap, fmt);
    const int n = snprintf(l, sizeof l, "[MGPU][LINK] ");
    vsnprintf(l + n, sizeof l - (size_t)n, fmt, ap);
    va_end(ap);
    mgpu::diag::error(l);
}

long long qpc()
{
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}

bool module_dir(wchar_t *dir, size_t n)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm)) return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    wcscpy_s(dir, n, mod);
    return true;
}

// The lock's step from the mode and the rates above. Any thread.
void lock_apply(const char *why)
{
    const int mode = g_lock_mode.load(std::memory_order_relaxed);
    const int fixed = g_lock_fps100.load(std::memory_order_relaxed);
    const int autov = g_lock_auto100.load(std::memory_order_relaxed);
    int now = 0;
    if (mode == 1) now = fixed;
    else if (mode == 2) now = autov > 0 ? autov : fixed;
    if (now != 0 && (now < 1000 || now > 48000)) now = 3846;
    const int was = g_lock_now100.exchange(now, std::memory_order_relaxed);
    g_step_us.store(now > 0 ? (int)(100000000.0 / (double)now + 0.5) : 0, std::memory_order_relaxed);
    if (was != now)
    {
        if (now > 0) say("the game is held at %.2f fps while frames go to the output program (%s; %s).", now / 100.0,
                         mode == 1 ? "fixed, LinkFps" : (autov > 0 ? "automatic: the display's rate / frames shown per game frame" : "automatic, LinkFps until the output program has measured"), why);
        else say("the game's frame rate is not held (LinkFpsMode=0; %s).", why);
    }
}

// One whole-number key of mgpu.ini, read on its own (the panel asks before any arm).
int read_one_key(const char *key, int dflt, int lo, int hi)
{
    wchar_t dir[MAX_PATH];
    if (!module_dir(dir, MAX_PATH)) return dflt;
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", dir);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return dflt;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return dflt;
    buf[got] = '\0';
    const char *x = mgpu::config::find(buf.data(), got, key);
    if (x == nullptr) return dflt;
    const int n = atoi(x);
    return (n < lo || n > hi) ? dflt : n;
}

// HostLink (absent = 1), LinkFps (absent = 38.46), FGInvertMV (the bridge's own key, read here because its module is not armed).
void read_keys(int &link, double &fps)
{
    link = 1; fps = 38.46; g_sgn = 1.0f;
    g_osd_flags = MGPU_LINK_OSD_FPS; g_osd_corner = 0u; g_osd_scale10 = 20u;
    wchar_t dir[MAX_PATH];
    if (!module_dir(dir, MAX_PATH)) return;
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", dir);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return;
    buf[got] = '\0';
    if (const char *v = mgpu::config::find(buf.data(), got, "HostLink")) link = atoi(v) != 0 ? 1 : 0;
    if (const char *v = mgpu::config::find(buf.data(), got, "LinkFps"))
    {
        char *e = nullptr; const double d = strtod(v, &e);
        if (e != v && d >= 10.0 && d <= 480.0) fps = d;
    }
    if (const char *v = mgpu::config::find(buf.data(), got, "FGInvertMV")) g_sgn = (atoi(v) == 1) ? -1.0f : 1.0f;
    if (const char *v = mgpu::config::find(buf.data(), got, "LinkFpsMode"))
    {
        const int m = atoi(v);
        if (m >= 0 && m <= 2) g_lock_mode.store(m, std::memory_order_relaxed);
    }
    // the on-screen display's switches (the panel writes them; the host draws from them). Defaults as dllmain's.
    auto ikey = [&](const char *k, int dflt, int lo, int hi) -> int {
        const char *x = mgpu::config::find(buf.data(), got, k);
        if (x == nullptr) return dflt;
        const int n = atoi(x);
        return (n < lo || n > hi) ? dflt : n;
    };
    g_osd_flags = (ikey("OsdFps", 1, 0, 1) ? MGPU_LINK_OSD_FPS : 0u) | (ikey("OsdFrameTime", 0, 0, 1) ? MGPU_LINK_OSD_FRAMETIME : 0u) |
                  (ikey("OsdGameFps", 0, 0, 1) ? MGPU_LINK_OSD_GAMEFPS : 0u) | (ikey("OsdLatency", 0, 0, 1) ? MGPU_LINK_OSD_LATENCY : 0u);
    g_osd_corner = (unsigned)ikey("OsdCorner", 0, 0, 3);
    g_osd_scale10 = (unsigned)ikey("OsdScale", 20, 3, 60);
}

void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &x);
}

void name_of(wchar_t *out, size_t n, const wchar_t *what, int k = -1)
{
    if (k >= 0) _snwprintf_s(out, n, _TRUNCATE, L"Local\\MgpuLink_%lu_%u_%ls%d", GetCurrentProcessId(), g_gen, what, k);
    else        _snwprintf_s(out, n, _TRUNCATE, L"Local\\MgpuLink_%lu_%u_%ls", GetCurrentProcessId(), g_gen, what);
}

// One shared texture like `like`, named. The flags that work are tried in this order; `flags` is in/out so the
// three planes of the three sets use what the first one settled on.
bool make_shared(const D3D12_RESOURCE_DESC &like, const wchar_t *what, int k, ID3D12Resource **res, HANDLE *h, int &flags)
{
    static const D3D12_RESOURCE_FLAGS tries[] = {
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
        D3D12_RESOURCE_FLAG_NONE };
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = E_FAIL;
    for (int t = (flags >= 0 ? flags : 0); t < (int)(sizeof tries / sizeof tries[0]); ++t)
    {
        D3D12_RESOURCE_DESC d = like;
        d.Alignment = 0; d.MipLevels = 1; d.DepthOrArraySize = 1; d.SampleDesc.Count = 1; d.SampleDesc.Quality = 0;
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Flags = tries[t];
        hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res));
        if (SUCCEEDED(hr)) { flags = t; break; }
        *res = nullptr;
        if (flags >= 0) break;   // the settled flags did not work for this plane: no second guess
    }
    if (FAILED(hr) || *res == nullptr)
    {
        complain("a shared texture (%ls%d, %llux%u format %u) could not be made, hr=0x%08lX.", what, k,
                 (unsigned long long)like.Width, like.Height, (unsigned)like.Format, (unsigned long)hr);
        return false;
    }
    wchar_t nm[96];
    name_of(nm, 96, what, k);
    hr = g_dev->CreateSharedHandle(*res, nullptr, GENERIC_ALL, nm, h);
    if (FAILED(hr) || *h == nullptr)
    {
        complain("CreateSharedHandle failed for %ls%d, hr=0x%08lX.", what, k, (unsigned long)hr);
        return false;
    }
    return true;
}

void free_all()
{
    // 2026-12-09: the last frame's copies into these textures may still be running on the output card (the queue was
    // signalled, not waited for). A texture released under a running copy is the kind of thing a driver answers with a
    // reset - and after a reset the program cannot be started again. So: up to 200 ms for the fence to pass the last
    // frame. A device that is gone answers at once (its fence reads all ones).
    if (g_fence != nullptr && g_n != 0ull)
    {
        const ULONGLONG t0 = GetTickCount64();
        while (g_fence->GetCompletedValue() < g_n && GetTickCount64() - t0 < 200ull) Sleep(1);
    }
    for (unsigned k = 0; k < RING; ++k)
    {
        if (g_hcol[k]) { CloseHandle(g_hcol[k]); g_hcol[k] = nullptr; }
        if (g_hdep[k]) { CloseHandle(g_hdep[k]); g_hdep[k] = nullptr; }
        if (g_hmv[k])  { CloseHandle(g_hmv[k]);  g_hmv[k] = nullptr; }
        if (g_hhl[k])  { CloseHandle(g_hhl[k]);  g_hhl[k] = nullptr; }
        if (g_hl[k])  { g_hl[k]->Release();  g_hl[k] = nullptr; }
        if (g_col[k]) { g_col[k]->Release(); g_col[k] = nullptr; }
    }
    g_tile_on.store(0u, std::memory_order_relaxed);
    if (g_hl_zero) { g_hl_zero->Release(); g_hl_zero = nullptr; }
    for (unsigned k = 0; k < RING; ++k)
    {
        if (g_dep[k]) { g_dep[k]->Release(); g_dep[k] = nullptr; }
        if (g_mv[k])  { g_mv[k]->Release();  g_mv[k] = nullptr; }
    }
    if (g_hfence) { CloseHandle(g_hfence); g_hfence = nullptr; }
    if (g_fence) { g_fence->Release(); g_fence = nullptr; }
    if (g_hdr) { UnmapViewOfFile(g_hdr); g_hdr = nullptr; }
    if (g_map) { CloseHandle(g_map); g_map = nullptr; }
    if (g_ev) { CloseHandle(g_ev); g_ev = nullptr; }
    if (g_proc) { CloseHandle(g_proc); g_proc = nullptr; }
    if (g_nq) { g_nq->Release(); g_nq = nullptr; }
    g_up = false; g_pending = false; g_n = 0; g_has_dep = false; g_has_mv = false;
}

void turn_off(const char *why)
{
    complain("OFF for this arm: %s The bridge thread presents the frames itself from here on (no frame generation: "
             "it is not armed while the link is on). HostLink=0 in mgpu.ini runs the add-on without the link.", why);
    g_on.store(false, std::memory_order_release);
    if (g_hdr) { g_hdr->quit = 1u; if (g_ev) SetEvent(g_ev); }
    free_all();
}

// THE OUTPUT PROGRAM, STARTED AGAIN (2026-12-08). A report from a PC with two RTX 5090 at 7680x2160, 200 fps: after a
// new map had loaded the output program was gone, and frame generation with it until the game was started again -
// turn_off above is for the whole arm, whatever ended the program. Now, when the program exits, reports a failure or
// hangs (handoff): its log is kept (mgpu_host_prev.log - the next start writes mgpu_host.log anew), the link's objects
// are freed, and 3 s later the next frame brings the link up again under new names, as an arm does. Meanwhile the
// bridge thread shows the frames, as it does before the first start. Not started again: when the output card's device
// in THIS process is gone too (a driver reset took every device on that card; the reason is said, and the game has to
// be started again), after 5 starts in a run, or when two starts in a row each ended within 20 s (it would only go
// round). The game side's tab says which of these it was (lost()).
constexpr int kRestartMax = 5;
std::atomic<int> g_lost_why{0};
std::atomic<unsigned> g_lost_code{0u};
std::atomic<int> g_restarts{0};
std::atomic<int> g_lost_final{0};
std::atomic<long long> g_retry_at{0};   // the counter's value from which record() brings the link up again; 0 = nothing pending
long long g_up_qpc = 0;                 // when the program was last started (the bridge thread)
int g_quick = 0;                        // starts in a row that ended within 20 s

void host_lost(int why, unsigned code, const char *text)
{
    const long long now = qpc();
    const HRESULT gone = g_dev != nullptr ? g_dev->GetDeviceRemovedReason() : S_OK;
    // A short run: ended within 20 s of its start - or, when it hung (why 3: 30 s pass before that is known, and the
    // picture stands still all the while), within 5 minutes. Two of those in a row and it is not started again
    // (2026-12-09: a program that hangs at every start was started 5 times, over two minutes of a still picture).
    const bool quick = g_up_qpc != 0 && g_qpf > 0 && now - g_up_qpc < (why == 3 ? 300ll : 20ll) * g_qpf;
    g_quick = quick ? g_quick + 1 : 0;
    const int done = g_restarts.load(std::memory_order_relaxed);
    {   // its log, before the next start writes over it
        wchar_t dir[MAX_PATH], a[MAX_PATH], b[MAX_PATH];
        if (module_dir(dir, MAX_PATH))
        {
            _snwprintf_s(a, MAX_PATH, _TRUNCATE, L"%lsmgpu_host\\mgpu_host.log", dir);
            _snwprintf_s(b, MAX_PATH, _TRUNCATE, L"%lsmgpu_host\\mgpu_host_prev.log", dir);
            (void)CopyFileW(a, b, FALSE);
        }
    }
    if (gone != S_OK)
    {
        g_lost_why.store(4, std::memory_order_relaxed); g_lost_code.store((unsigned)gone, std::memory_order_relaxed);
        g_lost_final.store(1, std::memory_order_relaxed);
        char w[420];
        snprintf(w, sizeof w, "%s And the output card's device in the game's process is gone as well (reason 0x%08lX: the driver was "
                 "reset - too much asked of the card or of the link between the cards is one cause). Nothing on that card can be "
                 "started again from here: the game has to be started again. The program's log is kept as mgpu_host\\mgpu_host_prev.log.",
                 text, (unsigned long)gone);
        turn_off(w);
        return;
    }
    g_lost_why.store(why, std::memory_order_relaxed); g_lost_code.store(code, std::memory_order_relaxed);
    if (done >= kRestartMax || g_quick >= 2 || g_qpf <= 0)
    {
        g_lost_final.store(1, std::memory_order_relaxed);
        char w[420];
        snprintf(w, sizeof w, "%s It is NOT started again: %s. The program's log is kept as mgpu_host\\mgpu_host_prev.log.", text,
                 done >= kRestartMax ? "it was started again 5 times in this run already"
                                     : "two starts in a row each ended at once (within 20 s, or hung within 5 minutes)");
        turn_off(w);
        return;
    }
    complain("the output program is gone: %s It is started again in 3 s (start %d of %d again in this run); until then the bridge "
             "thread presents the frames itself. Its log up to here is kept as mgpu_host\\mgpu_host_prev.log.", text, done + 1, kRestartMax);
    if (g_hdr) { g_hdr->quit = 1u; if (g_ev) SetEvent(g_ev); }
    free_all();
    ++g_gen; g_held = 0; g_pending = false;   // new names, as an arm has them
    g_restarts.store(done + 1, std::memory_order_relaxed);
    g_retry_at.store(now + 3ll * g_qpf, std::memory_order_relaxed);
}

bool same_shape(const D3D12_RESOURCE_DESC &a, const D3D12_RESOURCE_DESC &b)
{
    return a.Width == b.Width && a.Height == b.Height && a.Format == b.Format;
}

// The first record() with vectors and depth (or the 300th without): the shared objects, then the host.
bool bring_up(ID3D12CommandQueue *nq, ID3D12Resource *nr_final, ID3D12Resource *mvec, ID3D12Resource *depth)
{
    if (g_dev == nullptr || nq == nullptr) return false;
    if ((mvec == nullptr || depth == nullptr) && ++g_held < 300u) return false;
    g_dcol = nr_final->GetDesc();
    g_has_dep = depth != nullptr; g_has_mv = mvec != nullptr;
    if (g_has_dep) g_ddep = depth->GetDesc();
    if (g_has_mv) g_dmv = mvec->GetDesc();
    LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); g_qpf = f.QuadPart;

    wchar_t nm[96];
    name_of(nm, 96, L"hdr");
    g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)sizeof(mgpu_link_header), nm);
    if (g_map != nullptr) g_hdr = (mgpu_link_header *)MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(mgpu_link_header));
    name_of(nm, 96, L"ev");
    g_ev = CreateEventW(nullptr, FALSE, FALSE, nm);
    if (g_map == nullptr || g_hdr == nullptr || g_ev == nullptr)
    { turn_off("the shared header or its event could not be created."); return false; }
    memset(g_hdr, 0, sizeof *g_hdr);

    HRESULT hr = g_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g_fence));
    if (SUCCEEDED(hr)) { name_of(nm, 96, L"fence"); hr = g_dev->CreateSharedHandle(g_fence, nullptr, GENERIC_ALL, nm, &g_hfence); }
    if (FAILED(hr) || g_hfence == nullptr)
    {
        char w[160]; snprintf(w, sizeof w, "the shared fence could not be made (hr=0x%08lX).", (unsigned long)hr);
        turn_off(w); return false;
    }
    int flags = -1;
    for (unsigned k = 0; k < RING; ++k)
    {
        bool ok = make_shared(g_dcol, L"c", (int)k, &g_col[k], &g_hcol[k], flags);
        if (ok && g_has_dep) { int fl = -1; ok = make_shared(g_ddep, L"d", (int)k, &g_dep[k], &g_hdep[k], fl); }
        if (ok && g_has_mv)  { int fl = -1; ok = make_shared(g_dmv, L"m", (int)k, &g_mv[k], &g_hmv[k], fl); }
        if (!ok) { turn_off("a shared texture could not be made (the line above says which)."); return false; }
    }
    // THE HUD-LESS FRAME: three more like the frame. Not having them is no reason to stop: the frames go without.
    bool hl_made = false;
    if (hudless_wanted())
    {
        hl_made = true;
        for (unsigned k = 0; k < RING && hl_made; ++k)
        {
            int fl = flags;
            if (!make_shared(g_dcol, L"h", (int)k, &g_hl[k], &g_hhl[k], fl)) hl_made = false;
        }
        if (!hl_made)
        {
            for (unsigned k = 0; k < RING; ++k)
            {
                if (g_hhl[k]) { CloseHandle(g_hhl[k]); g_hhl[k] = nullptr; }
                if (g_hl[k]) { g_hl[k]->Release(); g_hl[k] = nullptr; }
            }
            complain("the HUD-less frame's shared textures could not be made (the line above says why): the frames go without it.");
        }
    }
    g_hl_sent = 0; g_hl_refused = 0; g_tile_frames = 0;
    nq->AddRef(); g_nq = nq;

    const LUID luid = g_dev->GetAdapterLuid();
    mgpu_link_header &h = *g_hdr;
    h.magic = MGPU_LINK_MAGIC; h.version = MGPU_LINK_VERSION; h.bytes = (uint32_t)sizeof h;
    h.game_pid = GetCurrentProcessId(); h.gen = g_gen;
    h.adapter_luid_low = luid.LowPart; h.adapter_luid_high = luid.HighPart;
    h.width = (uint32_t)g_dcol.Width; h.height = g_dcol.Height; h.color_fmt = (uint32_t)g_dcol.Format;
    const int cs = g_cs.load(std::memory_order_relaxed);
    h.color_space = cs >= 0 ? (uint32_t)cs : 0xFFFFFFFFu;
    if (g_has_dep) { h.depth_w = (uint32_t)g_ddep.Width; h.depth_h = g_ddep.Height; h.depth_fmt = (uint32_t)g_ddep.Format; }
    h.depth_inverted = g_inv ? 1u : 0u;
    if (g_has_mv) { h.mvec_w = (uint32_t)g_dmv.Width; h.mvec_h = g_dmv.Height; h.mvec_fmt = (uint32_t)g_dmv.Format; }
    h.ring = RING; h.shared_flags = (uint32_t)flags; h.qpc_freq = g_qpf;
    h.osd_flags = g_osd_flags; h.osd_corner = g_osd_corner; h.osd_scale10 = g_osd_scale10;
    h.render_lat_us = -1; h.pre_lat_us = -1;
    h.own_dlss5 = own_dlss5() ? 1u : 0u;
    if (hl_made) { h.hl_fmt = (uint32_t)g_dcol.Format; h.hl_w = (uint32_t)g_dcol.Width; h.hl_h = g_dcol.Height; }
    g_panel_req_seen = 0u; g_set_seen = 0u;   // a new header: its counters start at 0

    // the host: <add-on folder>\mgpu_host\mgpu_host.exe --link <pid> <gen>
    wchar_t dir[MAX_PATH];
    if (!module_dir(dir, MAX_PATH)) { turn_off("the add-on's own folder could not be found."); return false; }
    wchar_t hostdir[MAX_PATH], exe[MAX_PATH], cmd[MAX_PATH + 64];
    _snwprintf_s(hostdir, MAX_PATH, _TRUNCATE, L"%lsmgpu_host", dir);
    _snwprintf_s(exe, MAX_PATH, _TRUNCATE, L"%ls\\mgpu_host.exe", hostdir);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES)
    { turn_off("mgpu_host\\mgpu_host.exe is not beside the add-on (run the build script again)."); return false; }
    _snwprintf_s(cmd, MAX_PATH + 64, _TRUNCATE, L"\"%ls\" --link %lu %u", exe, GetCurrentProcessId(), g_gen);
    STARTUPINFOW si{}; si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, hostdir, &si, &pi))
    {
        char w[160]; snprintf(w, sizeof w, "mgpu_host.exe could not be started (error %lu).", GetLastError());
        turn_off(w); return false;
    }
    CloseHandle(pi.hThread);
    g_proc = pi.hProcess;
    g_up = true; g_first = true; g_n = 0; g_host_seen = 0;
    g_up_qpc = qpc();
    say("UP (arm %u): %ux%u format %u colour space %d | depth %s %ux%u format %u (%s) | vectors %s %ux%u format %u (the game's extent %ux%u) | "
        "%u shared sets, texture flags choice %d | output program started, pid %lu. Until it reports ready the bridge thread "
        "keeps presenting; after that every frame with a neural result goes to it.",
        g_gen, (unsigned)g_dcol.Width, g_dcol.Height, (unsigned)g_dcol.Format, cs,
        g_has_dep ? "yes" : "NO", g_has_dep ? (unsigned)g_ddep.Width : 0u, g_has_dep ? g_ddep.Height : 0u, g_has_dep ? (unsigned)g_ddep.Format : 0u,
        g_inv ? "inverted" : "normal",
        g_has_mv ? "yes" : "NO", g_has_mv ? (unsigned)g_dmv.Width : 0u, g_has_mv ? g_dmv.Height : 0u, g_has_mv ? (unsigned)g_dmv.Format : 0u,
        g_mw, g_mh, RING, flags, (unsigned long)pi.dwProcessId);
    return true;
}
}   // namespace

bool arm(ID3D12Device *ndev, unsigned w, unsigned h, unsigned mvec_w, unsigned mvec_h, bool depth_inverted)
{
    if (g_up || g_hdr != nullptr) release();   // an arm without a release in between
    int link = 1; double fps = 38.46;
    read_keys(link, fps);
    if (link == 0 || ndev == nullptr)
    {
        g_on.store(false, std::memory_order_release);
        mgpu::diag::info("[MGPU][LINK] HostLink=0: the link is off, the add-on runs as the bridge it was built from.");
        return false;
    }
    g_dev = ndev; g_w = w; g_h = h; g_mw = mvec_w; g_mh = mvec_h; g_inv = depth_inverted;
    ++g_gen; g_held = 0; g_pending = false; g_n = 0; g_shown_by_bridge = 0; g_mismatch = 0;
    // THE OUTPUT PROGRAM, STARTED AGAIN: an arm starts with nothing pending; what was counted in this run stays counted
    g_retry_at.store(0, std::memory_order_relaxed); g_quick = 0; g_up_qpc = 0;
    g_lost_final.store(0, std::memory_order_relaxed);
    g_lock_fps100.store((int)(fps * 100.0 + 0.5), std::memory_order_relaxed);
    lock_apply("at the arm");
    g_on.store(true, std::memory_order_release);
    say("armed: the neural frame, its vectors and its depth go to the output program (mgpu_host\\mgpu_host.exe) instead of this "
        "add-on's own frame generation and present. LinkFps is %.2f (the game's rate while frames go there: see the line above). The shared "
        "textures and the program come up with the first neural frame that has vectors and depth.", fps);
    return true;
}

bool on() { return g_on.load(std::memory_order_acquire); }

lost_info lost()
{
    lost_info i{};
    i.why = g_lost_why.load(std::memory_order_relaxed); i.code = g_lost_code.load(std::memory_order_relaxed);
    i.restarts = g_restarts.load(std::memory_order_relaxed);
    i.final = g_lost_final.load(std::memory_order_relaxed) != 0;
    i.retry_ms = -1;
    const long long at = g_retry_at.load(std::memory_order_relaxed);
    if (at != 0 && g_qpf > 0)
    {
        const long long left = at - qpc();
        i.retry_ms = left > 0 ? (int)(left * 1000ll / g_qpf) : 0;
    }
    return i;
}

bool own_dlss5()
{
    int v = g_own_nr.load(std::memory_order_relaxed);
    if (v < 0)
    {   // first question: the key as the file has it (absent = 0: DLSS 5 is the output side's). A change in the meantime wins.
        const int file = read_one_key("OwnDlss5", 0, 0, 1);
        int expected = -1;
        g_own_nr.compare_exchange_strong(expected, file, std::memory_order_relaxed);
        v = g_own_nr.load(std::memory_order_relaxed);
    }
    return v != 0;
}
void set_own_dlss5(bool on)
{
    if (on && g_own_absent.load(std::memory_order_relaxed) != 0)
    {
        say("OwnDlss5=1 asked for, but this session's stream has no DLSS 5 passes: it applies at the next start.");
        return;
    }
    const int was = g_own_nr.exchange(on ? 1 : 0, std::memory_order_relaxed);
    if (was != (on ? 1 : 0))
        say("OwnDlss5=%d (the panel): %s", on ? 1 : 0,
            on ? "this add-on runs DLSS 5 itself again"
               : "this add-on's DLSS 5 passes stop; the output program gets the frame as the game made it, for an add-on there to do DLSS 5");
}
bool skip_own_dlss5()
{
    if (g_own_absent.load(std::memory_order_relaxed) != 0) return true;   // no passes exist: nothing else is possible
    return g_on.load(std::memory_order_relaxed) && !own_dlss5();
}
bool wanted()
{
    static std::atomic<int> key{-1};
    int k = key.load(std::memory_order_relaxed);
    if (k < 0) { k = read_one_key("HostLink", 1, 0, 1); key.store(k, std::memory_order_relaxed); }
    return k != 0;
}
bool mv_half()
{
    static std::atomic<int> key{-1};
    int k = key.load(std::memory_order_relaxed);
    if (k < 0) { k = read_one_key("LinkMvHalf", 1, 0, 1); key.store(k, std::memory_order_relaxed); }
    return k != 0 && wanted();
}
std::atomic<int> g_hl_source{0};
void note_hl_source() { g_hl_source.store(1, std::memory_order_relaxed); }
static std::atomic<int> g_hl_ui{0};
void note_hl_ui() { g_hl_ui.store(1, std::memory_order_relaxed); g_hl_source.store(1, std::memory_order_relaxed); }
bool ui_auto()
{
    static std::atomic<int> key{-1};
    int k = key.load(std::memory_order_relaxed);
    if (k < 0) { k = read_one_key("LinkUiAuto", 0, 0, 1); key.store(k, std::memory_order_relaxed); }
    return k != 0 && hudless_wanted();
}
// A game's own way (a known shader) wins; with none, the experimental search counts as the way, and it is a HUD layer.
bool hl_is_ui() { return g_hl_ui.load(std::memory_order_relaxed) != 0 || (g_hl_source.load(std::memory_order_relaxed) == 0 && ui_auto()); }
bool hl_source_known() { return g_hl_source.load(std::memory_order_relaxed) != 0 || ui_auto(); }
// A CRC-32 kept in mgpu.ini as 0x........ (LinkTonemapCrc, LinkUiCrc), read from the file once; 0 = none.
static long long read_crc_key(const char *name)
{
    long long k = 0;
    wchar_t dir[MAX_PATH];
    if (module_dir(dir, MAX_PATH))
    {
        wchar_t path[MAX_PATH];
        _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", dir);
        FILE *f = nullptr;
        if (_wfopen_s(&f, path, L"rb") == 0 && f != nullptr)
        {
            std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
            const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
            fclose(f);
            if (got <= mgpu::config::MAX_BYTES)
            {
                buf[got] = '\0';
                if (const char *x = mgpu::config::find(buf.data(), got, name))
                    k = static_cast<long long>(strtoul(x, nullptr, 0) & 0xFFFFFFFFul);
            }
        }
    }
    return k;
}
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
static bool write_crc_key(const wchar_t *name, unsigned crc)
{
    MgpuIniLock lock;
    wchar_t dir[MAX_PATH];
    if (!module_dir(dir, MAX_PATH)) return false;
    wchar_t path[MAX_PATH], val[16];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", dir);
    _snwprintf_s(val, 16, _TRUNCATE, L"0x%08X", crc);
    return WritePrivateProfileStringW(L"MGPU", name, val, path) != FALSE;
}
unsigned tonemap_crc_saved()
{
    static std::atomic<long long> kept{-1};
    long long k = kept.load(std::memory_order_relaxed);
    if (k >= 0) return static_cast<unsigned>(k);
    k = read_crc_key("LinkTonemapCrc");
    kept.store(k, std::memory_order_relaxed);
    return static_cast<unsigned>(k);
}
unsigned ui_crc_saved()
{
    static std::atomic<long long> kept{-1};
    long long k = kept.load(std::memory_order_relaxed);
    if (k >= 0) return static_cast<unsigned>(k);
    k = read_crc_key("LinkUiCrc");
    kept.store(k, std::memory_order_relaxed);
    return static_cast<unsigned>(k);
}
bool ui_crc_save(unsigned crc) { return write_crc_key(L"LinkUiCrc", crc); }
bool tonemap_learn_wanted()
{
    static std::atomic<int> key{-1};
    int k = key.load(std::memory_order_relaxed);
    if (k < 0) { k = read_one_key("LinkTonemapLearn", 1, 0, 1); key.store(k, std::memory_order_relaxed); }
    return k != 0 && hudless_wanted();
}
bool tonemap_crc_save(unsigned crc) { return write_crc_key(L"LinkTonemapCrc", crc); }
bool hudless_wanted()
{
    static std::atomic<int> key{-1};
    int k = key.load(std::memory_order_relaxed);
    if (k < 0) { k = read_one_key("LinkHudLess", 1, 0, 1); key.store(k, std::memory_order_relaxed); }
    return k != 0 && wanted();
}
bool depth_at_dlss()
{
    static std::atomic<int> key{-1};
    int k = key.load(std::memory_order_relaxed);
    if (k < 0) { k = read_one_key("LinkDepthDlss", 1, 0, 1); key.store(k, std::memory_order_relaxed); }
    return k != 0 && g_on.load(std::memory_order_relaxed);
}
bool no_own_ngx()
{
    static std::atomic<int> link_key{-1};   // HostLink as the file has it (absent = 1), read once
    int k = link_key.load(std::memory_order_relaxed);
    if (k < 0) { k = read_one_key("HostLink", 1, 0, 1); link_key.store(k, std::memory_order_relaxed); }
    if (g_own_absent.load(std::memory_order_relaxed) != 0) return true;
    return k != 0 && !own_dlss5();
}
void note_no_own_passes()
{
    if (g_own_absent.exchange(1, std::memory_order_relaxed) == 0)
        say("no DLSS 5 pass of this add-on's own was created (OwnDlss5=0): the model is not put on the neural card by "
            "this process. DLSS 5 is the output side's.");
}

void set_lock(int mode, int fps100)
{
    if (mode >= 0 && mode <= 2) g_lock_mode.store(mode, std::memory_order_relaxed);
    if (fps100 >= 1000 && fps100 <= 48000) g_lock_fps100.store(fps100, std::memory_order_relaxed);
    lock_apply("the panel");
}
void set_menu_hold(int fps100)
{
    if (fps100 != 0 && (fps100 < 1000 || fps100 > 48000)) return;
    const int us = fps100 == 0 ? 0 : (int)(100000000.0 / (double)fps100 + 0.5);
    if (g_menu_hold_us.exchange(us, std::memory_order_relaxed) != us)
    {
        if (us == 0) say("in a menu the game is not held (the panel).");
        else say("in a menu the game is held at %.0f fps (the panel).", fps100 / 100.0);
    }
}
void set_menu_fps(int fps100)
{
    if (fps100 < 1000 || fps100 > 48000) return;
    const int us = (int)(100000000.0 / (double)fps100 + 0.5);
    if (g_menu_step_us.exchange(us, std::memory_order_relaxed) != us)
        say("in a menu, frames go across at %.2f a second (the display's rate / 1.04, the output program's figure); the game is not held there.", fps100 / 100.0);
}
void set_lock_auto(int fps100)
{
    if (fps100 < 1000 || fps100 > 48000) return;
    g_lock_auto100.store(fps100, std::memory_order_relaxed);
    lock_apply("the output program's figure");
}

bool blocks_game_panel() { return g_panel_allow.load(std::memory_order_relaxed) == 0 && owns_picture(); }
void panel_allow(bool on) { g_panel_allow.store(on ? 1 : 0, std::memory_order_relaxed); }
bool game_panel_open() { return g_overlay.load(std::memory_order_relaxed) != 0; }
std::atomic<unsigned long long> g_host_panel_ms{0ull};   // the header's host_panel_ms as handoff() last read it
std::atomic<unsigned> g_hold_state{0u}, g_hold_wait_ms{0u}, g_hold_vk{0u};   // for the header (handoff() writes them)
bool host_panel_holds_input()
{
    static bool holding = false;                 // the game's thread only
    static unsigned long long want_since = 0ull;
    const unsigned long long at = g_host_panel_ms.load(std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    const bool want = at != 0ull && (now < at || now - at < (unsigned long long)MGPU_LINK_PANEL_STALE_MS);
    if (!want)
    {
        holding = false; want_since = 0ull;
        g_hold_state.store(0u, std::memory_order_relaxed);
        return false;
    }
    if (holding) return true;
    if (want_since == 0ull) want_since = now;
    unsigned down = 0u;   // the first key or mouse button that is down (not blocked yet: ReShade's own answer is the real one)
    for (int vk = 1; vk < 255 && down == 0u; ++vk)
        if (vk != VK_CANCEL && (GetAsyncKeyState(vk) & 0x8000) != 0) down = (unsigned)vk;
    const unsigned waited = (unsigned)(now - want_since);
    g_hold_vk.store(down, std::memory_order_relaxed);
    if (down != 0u && waited < MGPU_LINK_PANEL_WAIT_MS)
    {
        g_hold_state.store(1u, std::memory_order_relaxed);
        return false;
    }
    holding = true;
    g_hold_wait_ms.store(waited, std::memory_order_relaxed);
    g_hold_state.store(2u, std::memory_order_relaxed);
    return true;
}
bool take_game_panel_request()
{
    unsigned n = g_panel_reqs.load(std::memory_order_relaxed);
    while (n != 0u)
        if (g_panel_reqs.compare_exchange_weak(n, 0u, std::memory_order_relaxed)) return true;   // several presses in one frame are one
    return false;
}
bool next_setting(unsigned &key, int &value)
{
    std::lock_guard<std::mutex> lk(g_set_mx);
    if (g_sets.empty()) return false;
    key = g_sets.front().key; value = g_sets.front().value;
    g_sets.erase(g_sets.begin());
    return true;
}

void note_colour_space(int code) { g_cs.store(code, std::memory_order_relaxed); }

void note_record_qpc(long long q, unsigned long long f)
{
    // the seal of frame f, read after its pass: the set record() filled for f gets f's own stamp (see host_link.hpp)
    if (g_up && g_pending && g_hdr != nullptr && f != 0ull && g_rec_frame == f) g_hdr->slot[g_slot].qpc_submit = q;
}

void note_osd(unsigned flags, unsigned corner, unsigned scale10)
{
    g_osd_live.store((int)((flags & 0xFFu) | ((corner & 0xFFu) << 8) | ((scale10 & 0xFFu) << 16)), std::memory_order_relaxed);
}

void scale_now(float x, float y) { g_sx = x; g_sy = y; }

unsigned long long g_cam_from = 0ull;    // the stream frame published last (the bridge thread: record and handoff)
uint16_t g_span_total = 0u, g_cut_total = 0u;   // mgpu_link_slot::span_total16 / cut_total16 (the bridge thread: record)
// THE OUTPUT PROGRAM HANGS WITHOUT ENDING. Its exit and a failure it reports are seen in handoff(); a program that is
// stuck inside a call (its Present, an add-on on its side) does neither, and its window - on top, with the last frame -
// stayed up for good while the game went on underneath. So handoff() also watches the count of frames it presented:
// MGPU_WD_SECONDS of frames handed to it (pauses in the hand-over are not counted: a menu, a loading screen) without
// one presented, and the program is stopped; the bridge thread shows the frames itself again, as after an exit.
#define MGPU_WD_SECONDS 30
unsigned long long g_wd_pres = 0ull;     // host_presented as last seen
long long g_wd_prev = 0, g_wd_acc = 0;   // QPC of the last publish, and the publishing time summed since it last presented
std::atomic<unsigned> g_mv_src_w{0u}, g_mv_src_h{0u}, g_mv_fitted{0u}, g_mv_fail{0u};
std::atomic<long> g_mv_fail_hr{0};
void note_mv_source(unsigned w, unsigned h, bool fitted)
{
    g_mv_src_w.store(w, std::memory_order_relaxed); g_mv_src_h.store(h, std::memory_order_relaxed);
    g_mv_fitted.store(fitted ? 1u : 0u, std::memory_order_relaxed);
}
void note_mv_fit_failed(unsigned step, long hr)
{
    g_mv_fail_hr.store(hr, std::memory_order_relaxed); g_mv_fail.store(step, std::memory_order_relaxed);
}

void record(ID3D12GraphicsCommandList *cl, ID3D12CommandQueue *nq, ID3D12Resource *nr_final,
            ID3D12Resource *mvec, ID3D12Resource *depth, float mv_el, unsigned long long f)
{
    if (!on() || cl == nullptr || nr_final == nullptr) return;
    if (!g_up)
    {   // THE OUTPUT PROGRAM, STARTED AGAIN: not before its 3 s are over
        const long long at = g_retry_at.load(std::memory_order_relaxed);
        if (at != 0)
        {
            if (qpc() < at) return;
            g_retry_at.store(0, std::memory_order_relaxed);
            say("the output program is started again now (start %d of %d again in this run).", g_restarts.load(std::memory_order_relaxed), kRestartMax);
        }
        if (!bring_up(nq, nr_final, mvec, depth))
        {
            if (!on() && g_restarts.load(std::memory_order_relaxed) != 0 && g_lost_final.load(std::memory_order_relaxed) == 0)
            {   // the link's own objects could not be made again
                g_lost_why.store(5, std::memory_order_relaxed); g_lost_final.store(1, std::memory_order_relaxed);
            }
            return;
        }
    }
    if (g_hdr != nullptr)
    {   // THE HUD REGION IN TILES: the output program's word, kept for the game's thread (it does not touch the header)
        for (unsigned i = 0; i < HL_TILE_WORDS; ++i) g_tile_bits[i].store(g_hdr->hl_tile_bits[i], std::memory_order_relaxed);
        g_tile_on.store(g_hdr->hl_tile_on != 0u && g_tile_broken.load(std::memory_order_relaxed) == 0 ? 1u : 0u, std::memory_order_release);
    }
    // A set that was recorded and never published (the present gate did not pass) is simply written again: g_n has
    // not moved, so this is the same set, and the host has not been told about it.
    if (!same_shape(nr_final->GetDesc(), g_dcol))
    {
        if (++g_mismatch <= 3ull) complain("frame %llu: the neural frame is not the shape the shared textures were made for; not sent.", f);
        return;
    }
    const unsigned k = (unsigned)(g_n % RING);
    uint32_t flags = 0u;
    barrier(cl, nr_final, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, g_col[k], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(g_col[k], nr_final);
    barrier(cl, g_col[k], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    barrier(cl, nr_final, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (g_has_dep && depth != nullptr && same_shape(depth->GetDesc(), g_ddep))
    {
        barrier(cl, depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(cl, g_dep[k], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(g_dep[k], depth);
        barrier(cl, g_dep[k], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        barrier(cl, depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        flags |= MGPU_LINK_HAS_DEPTH;
    }
    if (g_has_mv && mvec != nullptr && same_shape(mvec->GetDesc(), g_dmv))
    {
        barrier(cl, mvec, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(cl, g_mv[k], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(g_mv[k], mvec);
        barrier(cl, g_mv[k], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        barrier(cl, mvec, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        flags |= MGPU_LINK_HAS_MVEC;
        g_last_vec.store(qpc(), std::memory_order_relaxed);
    }
    mgpu_link_slot &s = g_hdr->slot[k];
    const bool cut = !(mv_el >= 1.0f) || mv_el > 8.0f;   // a cut or a stall, as the bridge's own generators read it
    s.frame = f; s.qpc_submit = 0; s.qpc_record = qpc(); s.qpc_publish = 0;   // qpc_submit: note_record_qpc(f), after the pass
    g_rec_frame = f;
    s.elapsed = cut ? 1.0f : mv_el;
    s.mv_scale_x = g_sgn * g_sx * s.elapsed; s.mv_scale_y = g_sgn * g_sy * s.elapsed;
    s.reset = (g_first || cut) ? 1u : 0u;
    {   // the running totals (see the slot): every recorded frame counts, published or not
        unsigned span = (unsigned)(s.elapsed + 0.5f);
        if (span < 1u) span = 1u;
        g_span_total = (uint16_t)(g_span_total + span);
        if (s.reset != 0u) g_cut_total = (uint16_t)(g_cut_total + 1u);
        s.span_total16 = g_span_total; s.cut_total16 = g_cut_total;
        flags |= MGPU_LINK_HAS_SPAN;
    }
    s.mv_ext_w = g_mv_src_w.load(std::memory_order_relaxed); s.mv_ext_h = g_mv_src_h.load(std::memory_order_relaxed);
    if ((flags & MGPU_LINK_HAS_MVEC) != 0u && g_mv_fitted.load(std::memory_order_relaxed) != 0u) flags |= MGPU_LINK_MV_FITTED;
    s.flags = flags;
    // The game's own camera for this frame, across the step from the frame recorded before it (sl_camera.cpp: the
    // block the game states to Streamline; steps over a frame that was left out are multiplied there). The output
    // program hands it to the frame generation on its side in place of an assumed camera. The step starts from the
    // frame PUBLISHED last (g_cam_from, set in handoff): a set that was recorded and never published is not a frame
    // the output program ever had.
    s.cam_ok = 0u; s.cam_frames = 0u; s.cam_prev = 0ull; s.cam_ver = 0u; s.cam_pad = 0u;
    if (mgpu::slcam::on())
    {
        const unsigned long long cam_before = g_cam_from;
        mgpu::slcam::camera c{};
        if (!cut && cam_before != 0ull && cam_before != f && mgpu::slcam::pair(cam_before, f, c))
        {
            memcpy(s.cam_c2p, c.clip_to_prev, 64); memcpy(s.cam_p2c, c.prev_to_clip, 64);
            memcpy(s.cam_v2c, c.view_to_clip, 64); memcpy(s.cam_c2v, c.clip_to_view, 64);
            memcpy(s.cam_pos, c.pos, 12); memcpy(s.cam_up, c.up, 12); memcpy(s.cam_right, c.right, 12); memcpy(s.cam_fwd, c.fwd, 12);
            s.cam_near = c.cam_near; s.cam_far = c.cam_far; s.cam_fov = c.fov; s.cam_aspect = c.aspect;
            s.cam_jit_x = c.jitter[0]; s.cam_jit_y = c.jitter[1];
            s.cam_mvs_x = c.mv_scale[0]; s.cam_mvs_y = c.mv_scale[1];
            memcpy(s.cam_tail, c.tail, 16);
            s.cam_ver = c.ver; s.cam_frames = c.frames; s.cam_prev = cam_before;
            s.cam_ok = 1u;
        }
    }
    g_first = false;
    g_slot = k; g_pending = true;
}

// THE HUD-LESS FRAME of the set record() just filled: from the transfer buffer (the game's copy of it, in the frame's
// slot) straight into h<k>. Same list, after record(); the buffer is in COMMON (a buffer is promoted to COPY_SOURCE).
void record_hl(ID3D12GraphicsCommandList *cl, ID3D12Resource *xfer, unsigned long long at, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &fp)
{
    if (!on() || !g_up || !g_pending || cl == nullptr || xfer == nullptr || g_hdr == nullptr) return;
    const unsigned k = g_slot;
    if (k >= RING || g_hl[k] == nullptr) return;
    if ((unsigned)fp.Footprint.Width != (unsigned)g_dcol.Width || fp.Footprint.Height != g_dcol.Height ||
        fp.Footprint.Format != g_dcol.Format)
    {
        if (++g_hl_refused <= 3ull)
            complain("the HUD-less frame in the slot is %ux%u format %u, the shared textures %llux%u format %u: not sent.",
                     fp.Footprint.Width, fp.Footprint.Height, (unsigned)fp.Footprint.Format,
                     (unsigned long long)g_dcol.Width, g_dcol.Height, (unsigned)g_dcol.Format);
        return;
    }
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = xfer; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp; src.PlacedFootprint.Offset = (UINT64)at;
    dst.pResource = g_hl[k]; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
    barrier(cl, g_hl[k], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier(cl, g_hl[k], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    g_hdr->slot[k].flags |= hl_is_ui() ? MGPU_LINK_HAS_UI : MGPU_LINK_HAS_HUDLESS;
    g_hdr->hl_sent = (uint32_t)++g_hl_sent;
    if (g_hl_sent == 1ull && hl_is_ui())
        say("THE UI LAYER: the first one goes to the output program with frame %llu (the game's HUD, drawn into a layer of its "
            "own, taken just before its final pass lays it over the scene). LinkHudLess=0 in mgpu.ini (or the output side's "
            "panel) stops it at the next start.", g_rec_frame);
    else if (g_hl_sent == 1ull)
        say("THE HUD-LESS FRAME: the first one goes to the output program with frame %llu (the game's picture right after its "
            "tone mapping, before the HUD). LinkHudLess=0 in mgpu.ini (or the output side's panel) stops it at the next start.", g_rec_frame);
}

// THE HUD REGION IN TILES (2026-12-07): see host_link.hpp
bool hl_tiles(unsigned *bits)
{
    if (bits == nullptr || g_tile_on.load(std::memory_order_acquire) == 0u) return false;
    for (unsigned i = 0; i < HL_TILE_WORDS; ++i) bits[i] = g_tile_bits[i].load(std::memory_order_relaxed);
    return true;
}
void record_hl_tiles(ID3D12GraphicsCommandList *cl, ID3D12Resource *xfer, unsigned long long at,
                     const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &fp, const hl_rect *r, unsigned n, unsigned long long bytes)
{
    if (!on() || !g_up || !g_pending || cl == nullptr || xfer == nullptr || g_hdr == nullptr || r == nullptr || n == 0u) return;
    const unsigned k = g_slot;
    if (k >= RING || g_hl[k] == nullptr || g_col[k] == nullptr) return;
    if ((unsigned)fp.Footprint.Width != (unsigned)g_dcol.Width || fp.Footprint.Height != g_dcol.Height ||
        fp.Footprint.Format != g_dcol.Format)
    {
        if (++g_hl_refused <= 3ull)
            complain("the HUD-less frame in the slot is %ux%u format %u, the shared textures %llux%u format %u: not sent.",
                     fp.Footprint.Width, fp.Footprint.Height, (unsigned)fp.Footprint.Format,
                     (unsigned long long)g_dcol.Width, g_dcol.Height, (unsigned)g_dcol.Format);
        return;
    }
    const bool ui = hl_is_ui();
    if (ui && g_hl_zero == nullptr)
    {   // nothing, as large as the frame: made once, never written (a new texture's memory is zero)
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC zd = g_dcol;
        zd.Flags = D3D12_RESOURCE_FLAG_NONE;
        const HRESULT zh = g_dev != nullptr ? g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &zd, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                                             nullptr, IID_PPV_ARGS(&g_hl_zero)) : E_POINTER;
        if (FAILED(zh) || g_hl_zero == nullptr)
        {
            g_hl_zero = nullptr;
            g_tile_broken.store(1, std::memory_order_relaxed); g_tile_on.store(0u, std::memory_order_release);
            complain("the HUD region in tiles: the empty texture for the UI layer could not be made (hr=0x%08lX). This frame goes "
                     "without its HUD layer; from the next one the region crosses whole again, for the rest of the run.", (unsigned long)zh);
            return;
        }
        g_hl_zero->SetName(L"mgpu_link: nothing (the UI layer outside its tiles)");
    }
    // h<k> whole first, on this card: the frame itself where no tile comes (the HUD-less frame: no HUD there, the two
    // are equal), nothing there (the UI layer). Then the tiles over it, each from its place in the transfer buffer.
    if (!ui) barrier(cl, g_col[k], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, g_hl[k], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(g_hl[k], ui ? g_hl_zero : g_col[k]);
    if (!ui) barrier(cl, g_col[k], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = xfer; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp;
    dst.pResource = g_hl[k]; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
    unsigned done = 0;
    for (unsigned i = 0; i < n; ++i)
    {
        const hl_rect &q = r[i];
        if (q.w == 0u || q.h == 0u || (unsigned)q.x + q.w > (unsigned)g_dcol.Width || (unsigned)q.y + q.h > g_dcol.Height) continue;
        src.PlacedFootprint.Offset = (UINT64)at + q.off;
        src.PlacedFootprint.Footprint.Width = q.w; src.PlacedFootprint.Footprint.Height = q.h;
        src.PlacedFootprint.Footprint.Depth = 1; src.PlacedFootprint.Footprint.RowPitch = q.pitch;
        cl->CopyTextureRegion(&dst, q.x, q.y, 0, &src, nullptr);
        ++done;
    }
    barrier(cl, g_hl[k], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    g_hdr->slot[k].flags |= ui ? MGPU_LINK_HAS_UI : MGPU_LINK_HAS_HUDLESS;
    g_hdr->hl_sent = (uint32_t)++g_hl_sent;
    g_hdr->hl_tile_bytes = (uint32_t)bytes; g_hdr->hl_tile_rects = done;
    g_hdr->hl_tile_frames = (uint32_t)++g_tile_frames;
    if (g_tile_frames == 1ull)
        say("THE HUD REGION IN TILES: the first one, with frame %llu - %u piece(s), %llu bytes instead of the whole region (the output "
            "program says where the HUD is; the rest of the picture is filled in on this card: %s). Its panel's switch turns it off at once.",
            g_rec_frame, done, bytes, ui ? "nothing, the UI layer" : "the frame itself, the HUD-less frame");
    if (g_hl_sent == 1ull)
        say(ui ? "THE UI LAYER: the first one goes to the output program with frame %llu (in tiles)."
               : "THE HUD-LESS FRAME: the first one goes to the output program with frame %llu (in tiles).", g_rec_frame);
}

bool handoff()
{
    if (!on() || !g_up || g_hdr == nullptr || g_nq == nullptr || g_fence == nullptr) return false;
    {   // the panel's on-screen display switches, live
        const int o = g_osd_live.load(std::memory_order_relaxed);
        if (o >= 0)
        {
            g_hdr->osd_flags = (uint32_t)(o & 0xFF); g_hdr->osd_corner = (uint32_t)((o >> 8) & 0xFF);
            g_hdr->osd_scale10 = (uint32_t)((o >> 16) & 0xFF);
        }
    }
    g_hdr->render_lat_us = g_rl_us.load(std::memory_order_relaxed);
    g_hdr->pre_lat_us = g_pre_us.load(std::memory_order_relaxed);
    {   // the overlay's state travels to the host from this thread (the header is this thread's to touch)
        const uint32_t ov = (uint32_t)g_overlay.load(std::memory_order_relaxed);
        if (g_hdr->overlay_open != ov) { g_hdr->overlay_open = ov; SetEvent(g_ev); }
    }
    {   // the output side's panel: this add-on's switch as it stands, and what that panel asked for since last time
        g_hdr->own_dlss5 = own_dlss5() ? 1u : 0u;
        g_hdr->mv_fit_hr = (int32_t)g_mv_fail_hr.load(std::memory_order_relaxed);
        g_hdr->mv_fit_fail = g_mv_fail.load(std::memory_order_relaxed);
        g_hdr->lock_mode = (uint32_t)g_lock_mode.load(std::memory_order_relaxed);
        g_hdr->lock_fps100 = (uint32_t)g_lock_fps100.load(std::memory_order_relaxed);
        g_hdr->lock_now_fps100 = (uint32_t)g_lock_now100.load(std::memory_order_relaxed);
        {
            const unsigned long long at = g_hdr->host_panel_ms;
            const bool was = g_host_panel_ms.load(std::memory_order_relaxed) != 0ull;
            g_host_panel_ms.store(at, std::memory_order_relaxed);
            g_hdr->hold_wait_ms = g_hold_wait_ms.load(std::memory_order_relaxed);
            g_hdr->hold_vk = g_hold_vk.load(std::memory_order_relaxed);
            g_hdr->hold_state = g_hold_state.load(std::memory_order_relaxed);
            if ((at != 0ull) != was)
                say(at != 0ull ? "the output side's panel is open: the game keeps the focus, its keys and mouse are held by the game side's ReShade"
                               : "the output side's panel is closed: keys and mouse are the game's again");
        }
        const unsigned req = g_hdr->game_panel_req;
        if (req != g_panel_req_seen) { g_panel_req_seen = req; g_panel_reqs.fetch_add(1u, std::memory_order_relaxed); }
        const unsigned put = g_hdr->set_put;
        if (put != g_set_seen)
        {
            if (put - g_set_seen > MGPU_LINK_SETS) g_set_seen = put - MGPU_LINK_SETS;   // older ones were written over
            std::lock_guard<std::mutex> lk(g_set_mx);
            for (; g_set_seen != put; ++g_set_seen)
            {
                const mgpu_link_set v = g_hdr->set[g_set_seen % MGPU_LINK_SETS];
                if (g_sets.size() < 64u) g_sets.push_back(v);
            }
        }
    }
    if (!g_pending)
    {   // a frame without a neural result: the bridge thread shows it in the add-on's own window, and the host is told
        // so that it takes its window out of the way at once
        if (g_bridge_hidden && g_overlay.load(std::memory_order_relaxed) == 0)
        {
            g_bridge_hidden = false;
            mgpu::gpu1::dcomp_set_visible(true);
        }
        ++g_hdr->bridge_shows;
        SetEvent(g_ev);
        ++g_shown_by_bridge;
        return false;
    }
    g_pending = false;
    g_cam_from = g_rec_frame;             // the frame the next one's camera step starts from
    const long long now = qpc();
    ++g_n;
    g_nq->Signal(g_fence, g_n);           // after the consume list on the same queue: the set is complete when this passes
    g_hdr->slot[g_slot].qpc_publish = now;
    MemoryBarrier();
    g_hdr->produced = g_n;
    MemoryBarrier();
    SetEvent(g_ev);

    // every frame (2026-12-09; it was every 60th: up to a second and a half of a still picture before the 3 s even began)
    if (g_proc != nullptr && WaitForSingleObject(g_proc, 0) == WAIT_OBJECT_0)
    {
        DWORD code = 0; GetExitCodeProcess(g_proc, &code);
        char w[220];
        snprintf(w, sizeof w, "the output program has exited (code %lu, state it last reported %u). Its own log is mgpu_host\\mgpu_host.log.",
                 (unsigned long)code, (unsigned)g_hdr->host_state);
        host_lost(g_hdr->host_state == 9u ? 2 : 1, (unsigned)code, w);
        if (g_bridge_hidden) { g_bridge_hidden = false; mgpu::gpu1::dcomp_set_visible(true); }
        return false;
    }
    const unsigned st = g_hdr->host_state;
    if (st == 9u)
    {
        if (g_proc) (void)WaitForSingleObject(g_proc, 300);   // it is on its way out: its log is whole once it has ended
        host_lost(2, 0u, "the output program reported a failure (see mgpu_host\\mgpu_host.log).");
        if (g_bridge_hidden) { g_bridge_hidden = false; mgpu::gpu1::dcomp_set_visible(true); }
        return false;
    }
    if (st != 0u && g_qpf > 0)
    {   // see MGPU_WD_SECONDS
        const unsigned long long pres_now = g_hdr->host_presented;
        if (pres_now != g_wd_pres || g_wd_prev == 0) { g_wd_pres = pres_now; g_wd_acc = 0; }
        else
        {
            long long dt = now - g_wd_prev;
            if (dt < 0) dt = 0;
            if (dt > g_qpf / 10) dt = g_qpf / 10;   // a pause in the hand-over is not time the program had frames to show
            g_wd_acc += dt;
        }
        g_wd_prev = now;
        if (g_wd_acc > (long long)MGPU_WD_SECONDS * g_qpf)
        {
            const BOOL stopped = (g_proc != nullptr) ? TerminateProcess(g_proc, 0x4D57u) : FALSE;
            char w[300];
            snprintf(w, sizeof w, "the output program presented nothing for %d s of frames handed to it and had not ended (state %u, "
                     "presented %llu): it hangs. It was %s. Its own log is mgpu_host\\mgpu_host.log.",
                     MGPU_WD_SECONDS, st, pres_now, stopped ? "stopped" : "NOT stopped (the system refused)");
            g_wd_acc = 0; g_wd_prev = 0;
            if (stopped && g_proc) (void)WaitForSingleObject(g_proc, 300);
            host_lost(3, 0u, w);
            if (g_bridge_hidden) { g_bridge_hidden = false; mgpu::gpu1::dcomp_set_visible(true); }
            return false;
        }
    }
    else { g_wd_prev = 0; g_wd_acc = 0; }
    if ((g_n % 1200ull) == 0ull)
    {
        const unsigned long long pres = g_hdr->host_presented;
        say("last 1200 frames published (%llu in all): the output program presented %llu of them, skipped %llu in all, state %u, "
            "mean time from the game's hand-over to its Present call %.1f ms | frames the bridge thread still showed itself: %llu.",
            g_n, pres - g_host_seen, (unsigned long long)g_hdr->host_skipped, st, (double)g_hdr->host_lat_us / 1000.0, g_shown_by_bridge);
        g_host_seen = pres;
    }
    if (st == 0u)
    {   // not ready yet: the frame was published (the host may already pick it up) and the bridge thread still presents it
        ++g_shown_by_bridge;
        return false;
    }
    g_last_pub.store(now, std::memory_order_relaxed);
    if (!g_bridge_hidden || mgpu::gpu1::dcomp_visual_rooted())
    {   // from here the host shows the frames: the add-on's own picture, which nothing presents any more, steps aside
        // (asked again whenever something else put it back on screen: one relaxed load a frame)
        g_bridge_hidden = true;
        mgpu::gpu1::dcomp_set_visible(false);
    }
    return true;
}

void note_latency(int render_us, int pre_us)
{
    g_rl_us.store(render_us, std::memory_order_relaxed);
    g_pre_us.store(pre_us, std::memory_order_relaxed);
}

void overlay(bool open) { g_overlay.store(open ? 1 : 0, std::memory_order_relaxed); }

bool owns_picture()
{
    if (!on()) return false;
    const long long last = g_last_pub.load(std::memory_order_relaxed);
    return last != 0 && g_qpf > 0 && qpc() - last <= g_qpf / 2;
}

// A MENU (2026-12-06): frames go to the host, but without the game's vectors for a quarter second. Cyberpunk 2077 does
// a menu's work a little each frame: held at the locked rate (39-58 fps) an arrow key or the wheel goes on as if still
// held, and the save list fills slowly - checked without MGPU Link, the game at 40 fps on its own: the same.
// Held at the display's rate it was 2-3 s; not held at all (some 300 fps), none. So the game is not held in a menu,
// and only frames a display's interval apart go across (menu_skip_frame): every one of 300 a second did not fit -
// 16-19 a second arrived, 60 on the TV.
static int menu_now(long long now)
{
    const long long last = g_last_pub.load(std::memory_order_relaxed);
    if (last == 0 || g_qpf <= 0 || now - last > g_qpf / 2) return 0;   // nothing went across lately: not this case
    const long long v = g_last_vec.load(std::memory_order_relaxed);
    const int free_now = (v == 0 || now - v > g_qpf / 4) ? 1 : 0;
    if (g_menu_free.exchange(free_now, std::memory_order_relaxed) != free_now)
        say(free_now ? "no vectors from the game for a quarter second (a menu): the game is not held, and frames go across at "
                       "the display's rate only, until the vectors are back."
                     : "the game's vectors are back: the game is held at the locked rate again, every frame goes across.");
    return free_now;
}

int lock_step_us()
{
    if (!on()) return 0;
    const long long last = g_last_pub.load(std::memory_order_relaxed);
    if (last == 0 || g_qpf <= 0) return 0;
    const long long now = qpc();
    if (now - last > g_qpf / 2) return 0;   // nothing went to the host in the last half second: a menu, a loading screen
    // a menu (see above): held at the panel's menu rate, or not at all - not held, the game drew some 460 frames a
    // second and the frames going across fell to 16-22 a second (2026-12-06): the cards were left no room for them.
    if (menu_now(now) != 0) return g_step_us.load(std::memory_order_relaxed) != 0 ? g_menu_hold_us.load(std::memory_order_relaxed) : 0;
    return g_step_us.load(std::memory_order_relaxed);
}

bool menu_skip_frame()
{
    if (!on() || g_qpf <= 0) return false;
    const long long now = qpc();
    static std::atomic<long long> sent{0};
    if (menu_now(now) == 0) { sent.store(0, std::memory_order_relaxed); return false; }
    const int us = g_menu_step_us.load(std::memory_order_relaxed);
    if (us <= 0) return false;                                   // the display's rate not told yet: every frame
    const long long gap = g_qpf * (long long)us / 1000000ll * 97 / 100;   // a little under the interval: never below the rate
    const long long was = sent.load(std::memory_order_relaxed);
    if (was != 0 && now - was < gap) return true;
    sent.store(now, std::memory_order_relaxed);
    return false;
}

void release()
{
    if (g_hdr != nullptr)
    {
        g_hdr->quit = 1u;
        if (g_ev) SetEvent(g_ev);
        if (g_proc) (void)WaitForSingleObject(g_proc, 300);
        say("released after %llu published frame(s); the output program was told to stop.", g_n);
    }
    free_all();
    g_last_pub.store(0, std::memory_order_relaxed);
    g_on.store(false, std::memory_order_release);
}
}   // namespace mgpu::hostlink
