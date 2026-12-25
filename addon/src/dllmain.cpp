// MGPU Bridge - Cross-Adapter Bridge, Milestone 0 (Gate P0)
//
// T1: register the add-on with stock ReShade, write one init log line.
// T2: per device event, a provisional game-LUID capture (first d3d12
//     device) and a one-time adapter-table enumeration; the selection
//     itself is deferred to the swapchain-derived game LUID (init_swapchain)
//     - the four rules of brief section 06 live in adapter.hpp/adapter.cpp.
// T3: the bridge thread (spawned on the game thread from
//     on_init_swapchain only, never from on_init_device and never from
//     DllMain) creates the private device on the selected adapter;
//     destroy_device events are logged, and the game's own device
//     release triggers the bridge thread's orderly teardown.
// T4: captures this module's own HMODULE at DLL_PROCESS_ATTACH and exposes
//     it via mgpu::module_handle() - the window class's hInstance must be
//     the add-on's handle, and GetModuleHandle(nullptr) returns the game's
//     module, not ours (brief section 00, exception 1).
//
// Convention verified against crosire/reshade v6.8.0
// (18deaa52de0c425a78b329e9cb3c497281cd00ec), include/reshade.hpp,
// include/reshade_events.hpp and examples/01-fps_limit: add-ons export
// NAME and DESCRIPTION, and DllMain calls reshade::register_addon(hModule),
// which fails cleanly if ReShade is absent or its add-on API is older
// than RESHADE_API_VERSION.
//
// API 20 note (verified in reshade_events.hpp at the pinned SHA): there
// is no reshade_init / reshade_unload addon event, and no
// device_removed / device_restored. The device lifecycle event is
// destroy_device - void (api::device *) - fired before
// ID3D12Device::Release. Teardown is therefore driven from
// destroy_device on the game's device.
//
// get_native() returns uint64_t: unwrapping it to ID3D12Device * needs
// reinterpret_cast, not static_cast (integer to pointer is only
// reinterpret_cast). GetAdapterLuid() takes no parameters and returns
// the LUID by value - there is no SUCCEEDED to check.

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>   // R241d: IDXGISwapChain::GetFullscreenState
#include <cstdio>     // P1.6: snprintf. This file had no formatted logging before.
#include <cstring>    // R137: strstr, to spot the depth tap by its effect name.
#include <cwchar>     // R142: wcsrchr, to split our own module path for [R142].
#include <atomic>     // R138: the present counter and the said-once flags.
#include <mutex>      // MGPU Link: the HUD-less frame's armed lists (hlfind)
#include <array>
#include <string>
#include <algorithm>
#include <unordered_map>
#include <vector>
#include <chrono>     // T1.1 FrameCap (FrameCap line present only)
#include <thread>     // T1.1 FrameCap

// ---- R141: BUILD IDENTITY, SAID ONCE, FIRST ----
//
// The add-on has never logged what it is. ReShade prints
// 'Registered add-on "MGPU Bridge" v0.0.0.0' - the version field was never
// filled in - so every report has had to identify the build by the FILE SIZE
// IN BYTES. Two days of issue 15 triage were spent that way, and one run was
// nearly taken against a stale binary because 382,464 and 416,768 look alike
// in a folder listing.
//
// __DATE__ and __TIME__ are deliberate: they need no CI change and no build
// system co-operation, and a timestamp cannot be stale in the way a version
// constant that somebody forgot to bump can be. The version string beside it
// is bumped by hand at release and the two disagreeing is itself information.
// R173. BUMPED 2026-09-19, and the comment above had already named this exact
// hazard: "the version string beside it is bumped by hand at release and the
// two disagreeing is itself information". It was not bumped when this tree
// became 0.2.4, so the first Cyberpunk run of the R167 build reported
// "MGPU Bridge 0.2.3 | built Sep 19 2026 14:44:47" - a correct timestamp under
// a wrong name, on the one line whose entire job is to stop a report
// misidentifying a build. Caught by a control run rather than by a reader,
// which is the only reason it is not in somebody's issue thread.
// R141: the log must say which build wrote it. 0.2.5 + R210 + R208 (FP16, off).
// R369: bumped to 0.5.1. It was NOT bumped for 0.5.0 - every 0.5.0 log says "MGPU Bridge 0.4.0" (the
// R173 hazard above, again; the first 0.5.0 report quoted it).
#define MGPU_VERSION_STR "0.6.0"


// ---- P6.4: the overlay panel ----
//
// reshade.hpp wires up the ImGui function table ONLY when IMGUI_VERSION_NUM is
// already defined when it is included - the block is #if'd on that - and the
// table is bound inside register_addon. So imgui.h has to come first, in THIS
// translation unit, because this is where register_addon is called.
//
// GUARDED, because the ImGui headers are a dependency this repo may not carry
// and a build that fails on the rig at 3am is worse than a build with no panel.
// Without them the add-on compiles exactly as before and the P6.3 hotkeys are
// the control; the startup log says which of the two you got, so a missing
// panel is never a mystery.
//
// P7.1: TWO THINGS THE HEADER DEMANDS AND WILL NOT INFER.
//   1. ImTextureID must be 8 bytes. reshade_overlay.hpp has a static_assert on
//      exactly that, because ReShade passes a resource_view through it. ImGui's
//      default is a void*, which IS 8 bytes on x64 - the assert would pass - but
//      ReShade itself is compiled with ImTextureID=ImU64 and a type that merely
//      happens to be the same width is not the same type in the structs either
//      side of the table. Define it, the way ReShade's own build does.
//   2. The version must be EXACTLY 19250 (ImGui 1.92.5). reshade_overlay.hpp
//      #errors on anything else - the function table is a version-numbered
//      struct of raw pointers, so a near-miss is a silent ABI mismatch and the
//      header refuses rather than letting it happen. Vendor that exact tag.
#if defined(__has_include)
#  if __has_include(<imgui.h>)
#    define MGPU_HAVE_IMGUI 1
#    define ImTextureID ImU64
#    include <imgui.h>
#  endif
#endif

#include <reshade.hpp>

#include "adapter.hpp"
#include "diag.hpp"
#include "gpu1_context.hpp"
#include "nr16.hpp"       // R219-2: the panel reads the 16-bit keys with nr16's reader
#include "residual.hpp"   // R319a: one relaxed load, to word the x2 line
#include "chain_colour_space.hpp"   // R353: ChainColorSpace=auto follows the game chain's colour space
#include "discovery.hpp"  // D1 (0.3.0 R&D): the discovery calibrator, off unless Discovery=1
#include "live_panel.hpp"     // PanelOverPicture (N01950): own file, off unless PanelOverPicture=1
#include "panel_simple.hpp"   // the player-facing panel; its layout is panel_simple.txt
#include "latency_probe.hpp"  // D1.5a (0.3.0 R&D): read-only latency probe, off unless LatencyProbe=1
#include "journal.hpp"        // D2.0: what / when / why journal, off unless Journal=1
#include "stall_watch.hpp"    // D2.0: stall watch, off unless StallWatch=N
#include "own_reflex.hpp"     // D2.0: our Reflex for case-B titles, off unless OwnReflex=1
#include "log_queue.hpp"      // D2.0: the log queue (its worker starts only with a D2.0 line)
#include "fg_map.hpp"         // D2.0 NR step one: read-only frame-gen vector map, off unless NRFrameFilter=1
#include "dx11_probe.hpp"     // DX11 transport-hop probe, off unless Dx11Probe=1 (DX11_CONTRACT_LEDGER.md)
#include "dx11_producer.hpp"  // R227: the DX11 producer, off unless DX11=1 (DX11_CONTRACT_LEDGER.md section 7)
#include "mvec_census.hpp"
#include "mvec_extract.hpp"   // R280: the virtual velocity target (D3D12, no NGX contract) - own file pair, own keys
#include "tex_census.hpp"     // R279: TexCensus=1 instrument, off by default (removable)    // R253: what a D3D11 title exposes for vectors, off unless MVecCensus=1 (section 13)
#include "calibrator.hpp"
#include "probe.hpp"
#include "sl_probe.hpp"   // SL1
#include "fg_gpu1.hpp"    // R392: the panel's live switches of the frame-generation discovery keys (ui_get / ui_set)
#include "host_link_proto.h"   // MGPU Link: the keys of the settings the output side's panel can change
#include "host_link.hpp"  // MGPU Link: the rate lock while frames go to the output program, the game chain's colour space
#include "sl_camera.hpp"  // R379: the game's camera block for frame generation from slSetConstants, off unless FGCamera=1
#include "alt_ffx_hook.hpp"  // R381: N01950's FidelityFX hook as the FSR contract route, off unless FfxHook=1
#include "alt_ngx_hook.hpp"  // R377: N01950's inline NGX hook as an alternative route, off unless NgxHook=1
#include "depth_src.hpp"  // R376: the game's own depth as a lane source, off unless DepthSource=1|2|3
#include "sl_tags.hpp"    // R300c/R300d (Dom's R220/R221): the Streamline-tagged vectors
#include "t119_keys.hpp"  // R300 (T1.19): Dom's keys, every one absent = off
#include "fg_instr.hpp"  // U2 (local build): vblank_qpc, the display's clock for FrameCapSync
#include "startup_trace.hpp" // R313
#include "worker.hpp"

extern "C" __declspec(dllexport) const char *NAME = "MGPU Link";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Cross-Adapter Bridge P0: second ReShade effect runtime on a second GPU";

#define MGPU_STR2(s) #s
#define MGPU_STR(s) MGPU_STR2(s)

// T4 (brief section 00, exception 1): the add-on's own module handle,
// captured at DLL_PROCESS_ATTACH. GetModuleHandle(nullptr) returns the
// *game's* module, not ours, so the T4 window class's hInstance must be
// this handle. The accessor is declared in worker.cpp (the file manifest
// is closed, so no new header is added); it is ordinary C++ linkage,
// resolved within this DLL at link time.
static HMODULE g_module = nullptr;

namespace mgpu
{
    HMODULE module_handle()
    {
        return g_module;
    }
}

// T2: both init_device and init_swapchain are the game's own separate API
// calls - ReShade's CreateDXGIFactory1 hook is fully unwound when they
// fire, so the enumeration's factory creation does not recurse into
// add-on init. (Swapchain CREATION stays off the game thread entirely -
// that is the re-entrancy hazard, handled in T4+.)
// The bridge thread is deliberately NOT started here. UE5 probes every
// adapter before settling, and ReShade loads and unloads this add-on once
// per probe - five cycles per launch on this rig. A thread started here
// would wait on a ready event that cannot be set (rule 2: no selection is
// possible before a swapchain exists), and would then be torn down inside
// ReShade's unload window. That killed the game process on the rig: the
// module unmaps while the thread is still executing inside it and the
// thread faults on unmapped code, with no log line possible because the
// code that would write it is gone. It is a race - the same binary
// launched cleanly minutes earlier - so the fix is to have no thread
// during a probe cycle at all, not to make the teardown faster.
// ensure_started() therefore lives only in on_init_swapchain, which fires
// once, on the real render device.
static void on_init_device(reshade::api::device *device)
{
    // Every device event is logged; the first d3d12 one also captures the
    // provisional game LUID and builds the adapter table. No selection
    // here - brief rule 2 defers it to the swapchain-derived game LUID
    // (on_init_swapchain).
    mgpu::adapter::on_device(device);

    // ---- R101b RETRACTED. init_device was the wrong place. ----
    //
    // MEASURED: Dragon Sword and Dawnwalker stopped LAUNCHING - "Failed to
    // load add-on" on a SECOND D3D12CreateDevice, after the first instance
    // had unregistered. Plague Tale survived because its init order creates
    // the device once.
    //
    // The install site was not the real defect; it EXPOSED one. We patch
    // GetProcAddress slots in ~150 modules and nothing ever put them back, so
    // an add-on unload left every one of those slots pointing into a DLL that
    // is no longer there. install() at init_device made that unload/reload
    // cycle happen with the patches live. uninstall() is now called at
    // detach - see DllMain - and the install goes back to the swapchain
    // one-shot, which launched on every title.
    //
    // The early-install idea is NOT dead, but it needs a module walk that
    // does not depend on ToolHelp and an unload path that is proven first.
}

// ---- R78: THE MOTION VECTOR TRANSPORT'S ONE LINE OF GLUE ----
//
// The probe calls this from the render-target bind event, mid-frame, with the
// game's command list already open and the source already transitioned to
// copy_source - the probe issues that barrier and puts it back, because the
// barrier is a ReShade type and gpu1_context holds none.
//
// A FUNCTION POINTER RATHER THAN A CALL. probe.cpp does not include
// gpu1_context.hpp and must not start: the probe is a diagnostic that has to
// keep working in a build where the stream is inert, and a direct call would
// make the acquisition layer depend on the transport layer. So the transport
// hands the probe a pointer at startup and the probe knows nothing about what
// is on the other end of it.
//
// Inert unless MVec=3 and the stream is armed - the check is inside
// stream_mvec_copy, under the mutex that owns the answer.
// D2.0: finish_present is subscribed in DllMain with every other event; with
// OwnReflex off the handler returns after one load. Declared here because
// on_finish_present is defined beside on_present.
static void on_finish_present(reshade::api::command_queue *, reshade::api::swapchain *swapchain);

static void mgpu_mvec_transport_hook(void *cmd_list_native, unsigned long long resource)
{
    mgpu::gpu1::stream_mvec_copy(cmd_list_native, resource);
}
// MGPU Link (2026-12-02): the same copy, called from the calibrator at the game's own DLSS evaluate. Marked, because
// only there may the copy resample vectors of another size on the game's command list (gpu1_context, mvfit: the
// command list's state is NGX's to overwrite right after, and the game's - or Streamline's - to set again after that).
namespace mgpu::gpu1 { void eval_copy_scope(bool on);
                       void stream_depth_eval(void *cmd_list, unsigned long long depth, unsigned area_w, unsigned area_h,
                                              unsigned area_x, unsigned area_y); }
void hl_rec_at_dlss();   // see THE FRAME AFTER TONE MAPPING, RECORDED (hlfind)
static void mgpu_mvec_eval_hook(void *cmd_list_native, unsigned long long resource)
{
    if (!mgpu::hostlink::hl_source_known()) hl_rec_at_dlss();   // a game with no known way: its DLSS call is marked in the record
    mgpu::gpu1::eval_copy_scope(true);
    mgpu::gpu1::stream_mvec_copy(cmd_list_native, resource);
    mgpu::gpu1::eval_copy_scope(false);
    // MGPU Link: the depth of the same call (what the game hands DLSS, and tags for its own frame generation), into the
    // depth lane of the frame being made; the tap's copy is then left out for that frame (gpu1_context, depthfit).
    if (mgpu::hostlink::depth_at_dlss())
    {
        mgpu::calibrator::table dt;
        if (mgpu::calibrator::read(dt) && dt.depth != 0ull)
            mgpu::gpu1::stream_depth_eval(cmd_list_native, dt.depth, dt.sub_w, dt.sub_h, dt.depth_x, dt.depth_y);
    }
}
// R300d (Dom's R221, T1.5). SLT1 callback: capture while the game's ResourceTag is valid. Installed only
// with SLTagsCapture=1|2 (on_init_swapchain, after the ini is read).
static void mgpu_tagged_mvec_capture_hook(void *cmd_list_native, unsigned long long resource,
                                          unsigned declared_state, int lifecycle)
{
    mgpu::gpu1::stream_mvec_copy_tagged(cmd_list_native, resource, declared_state, lifecycle);
}
// R232: the D3D11 twin - the game's context and its DLSS MotionVectors go to
// the DX11 producer, which hops them. Inert unless DX11=1 (one load).
static void mgpu_mvec_transport_hook_d3d11(void *context, unsigned long long resource)
{
    mgpu::dx11producer::on_mvec(context, reinterpret_cast<void *>(static_cast<uintptr_t>(resource)));
}

// R241d. DirectComposition composes through DWM, and DWM does not compose
// over an exclusive-fullscreen surface: a ROOTED visual shows nothing (Skyrim
// SK-3: Windowed=FALSE, DISCARD, ALLOW_MODE_SWITCH; NR on screen per the log,
// nothing visible). Our own IDXGISwapChain query on the game chain, one line.
static void note_game_fullscreen(reshade::api::swapchain *swapchain, const char *when)
{
    if (swapchain == nullptr || !mgpu::gpu1::dcomp_overlay_mode()) return;
    IDXGISwapChain *sc = reinterpret_cast<IDXGISwapChain *>(static_cast<uintptr_t>(swapchain->get_native()));
    if (sc == nullptr) return;
    BOOL fs = FALSE;
    if (FAILED(sc->GetFullscreenState(&fs, nullptr))) return;
    if (mgpu::strace::on()) mgpu::strace::ev(mgpu::strace::R_GT_SWAP, "game-fullscreen-state", fs ? "EXCLUSIVE" : "windowed/borderless");   // R313
    char l[640];
    if (fs)
    {
        snprintf(l, sizeof l,
                 "[MGPU][R241] the game's swap chain is EXCLUSIVE FULLSCREEN (%s). With DcompOverlay=1 the neural "
                 "output is a GPU 1 surface that reaches the display only through DWM composition; while the game "
                 "holds the display's direct flip (fullscreen, with or without optimizations) it is NOT shown - it "
                 "appears only on alt-tab. Set the game to windowed or borderless (Skyrim launcher: Windowed Mode + "
                 "Borderless), or leave DcompForceWindowed on so the add-on does it (R242).", when);
        mgpu::diag::error(l);
    }
    else
    {
        snprintf(l, sizeof l, "[MGPU][R241] the game's swap chain is windowed/borderless (%s): DirectComposition can show over it.", when);
        mgpu::diag::info(l);
    }
}
// R242. With DcompOverlay=1 on a D3D11 title, the composed output is not
// shown while the game holds the display's direct flip (fullscreen with
// optimizations: visible only on alt-tab, SK-3). Our output is a GPU 1
// surface and reaches a GPU 0 display only through DWM composition, so the
// game's chain must be windowed: created windowed here, and a later request
// for fullscreen refused. The game's fullscreen window is already a popup
// covering the monitor, so windowed in it is borderless - ReShade's own
// ForceWindowed does the same. D3D12 titles and DcompOverlay=0 are untouched.
// DcompForceWindowed=0 turns it off. Our own composition chain is D3D12 and
// never reaches the condition.
static std::atomic<unsigned> g_force_windowed_n{0};
static int g_mvec_tap12 = 0;   // R277: MVecTap on a D3D12 game chain, read once at init
static bool g_r280o_eval_yield = false;   // R280o: the evaluate route has delivered - the tap yields for the session (game render thread only)
// R273c. The R242 rule under the R273 detection: on a rig with more than one
// display the composition decision can still be PENDING when the game creates
// its first D3D11 chain (create_swapchain fires before the chain exists, so
// before the window and the game's card are known). A chain created exclusive
// fullscreen there would hold the display's direct flip, and a composition
// accepted a moment later would show nothing - SK-3's symptom, with no error
// anywhere. So while the decision is pending the chain is kept windowed as if
// composition were on; if the decision then refuses, the game simply runs
// windowed under the own-window mode, which works. Single display: the mode
// is never pending, so this is R242 exactly as it was.
static bool force_windowed_active(reshade::api::device_api api)
{
    // R277: D3D12 too. RE4 (2026-10-07) asked for exclusive fullscreen every
    // frame for two minutes; a D3D12 title that KEEPS it hides the composed
    // output exactly as SK-3 did on D3D11 (the chain holds the direct flip).
    // Same ReShade events, same mechanism; DcompForceWindowed=0 opts out.
    // R277c: back to D3D11 only. RE4-4 (mv52): refusing a D3D12 title's
    // exclusive request left it in a BORDERED window; on its own the game
    // ended borderless. A D3D12 title that really keeps exclusive still hides
    // the composition - a known limit until a title shows it.
    if (api != reshade::api::device_api::d3d11 || !mgpu::gpu1::dcomp_force_windowed()) return false;
    return mgpu::gpu1::dcomp_overlay_mode() || mgpu::gpu1::dcomp_overlay_undecided();
}
static bool on_create_swapchain(reshade::api::device_api api, reshade::api::swapchain_desc &desc, void *)
{
    if (!force_windowed_active(api) || !desc.fullscreen_state) return false;
    desc.fullscreen_state = false;
    const unsigned n = g_force_windowed_n.fetch_add(1) + 1;
    char l[360];
    snprintf(l, sizeof l,
             "[MGPU][R242] the game asked for an EXCLUSIVE FULLSCREEN D3D11 chain; created WINDOWED instead so the composed "
             "neural output can show (DcompOverlay=1%s). Its window already covers the monitor: borderless in effect. "
             "DcompForceWindowed=0 in mgpu.ini leaves the game's mode alone. (%u so far)",
             mgpu::gpu1::dcomp_overlay_undecided() ? ", composition decision still PENDING - kept windowed so it can show if accepted; if refused the game runs windowed under the own window" : "", n);
    mgpu::diag::warn(l);
    return true;
}
static bool on_set_fullscreen_state(reshade::api::swapchain *swapchain, bool fullscreen, void *)
{
    reshade::api::device *dev = (swapchain != nullptr) ? swapchain->get_device() : nullptr;
    if (fullscreen && dev != nullptr && force_windowed_active(dev->get_api()))
    {
        const unsigned n = g_force_windowed_n.fetch_add(1) + 1;
        if (n <= 8u || (n % 100u) == 0u)
        {
            char l[300];
            snprintf(l, sizeof l, "[MGPU][R242] the game asked to enter EXCLUSIVE FULLSCREEN (set_fullscreen_state); refused, "
                                  "the chain stays windowed so the composed output can show. (%u so far)", n);
            mgpu::diag::warn(l);
        }
        return true;   // prevent
    }
    // R277: capped like the R242 lines. RE4 called SetFullscreenState every
    // frame: 5156 observe lines in two minutes, one log post per frame on the
    // game thread (G1).
    static std::atomic<unsigned> s_observe_n{0};
    const unsigned on = s_observe_n.fetch_add(1) + 1;
    if (on <= 8u || (on % 100u) == 0u)
    {
        char l[240];
        snprintf(l, sizeof l, fullscreen ? "[MGPU][R241] set_fullscreen_state -> EXCLUSIVE FULLSCREEN: the composed neural output will not be visible from here (%u so far)"
                                         : "[MGPU][R241] set_fullscreen_state -> windowed: the composed neural output can be visible again (%u so far)", on);
        mgpu::diag::info(l);
    }
    return false;   // observe only
}

// R353: the GAME chain's colour space, as ReShade reports it, handed to the colour-space module as a
// small code of our own (no ReShade type crosses the file boundary). Game chain only: the bridge's own
// chain raises init_swapchain on the bridge thread, and its present never comes through on_present
// with the game chain's native. One relaxed store; nothing else.
static std::atomic<void *> g_r353_game_chain{nullptr};
static void u26_note_game(void *dev, void *chain);   // U26: defined with the on-screen display, below
static void u26_chain_destroyed(void *chain);
static void r353_note_colour_space(reshade::api::swapchain *swapchain)
{
    if (swapchain == nullptr) return;
    int code = 0;
    switch (swapchain->get_color_space())
    {
    case reshade::api::color_space::srgb_nonlinear:       code = 1; break;
    case reshade::api::color_space::extended_srgb_linear: code = 2; break;
    case reshade::api::color_space::hdr10_st2084:         code = 3; break;
    case reshade::api::color_space::hdr10_hlg:            code = 4; break;
    default:                                              code = 0; break;
    }
    mgpu::chain::note_game_colour_space(code);
    mgpu::hostlink::note_colour_space(code);   // MGPU Link: the output program states the same one
}

static void on_init_swapchain(reshade::api::swapchain *swapchain, bool resize)
{
    // D2.0: journal and stall watch read their keys once, here (never in
    // DllMain). Off: one ini read each, then one load.
    mgpu::lq::rearm();   // a new game device after a destroy_device in the same load
    // D2.0-9: start the log worker now, whatever the keys. From here on every
    // mgpu::diag line is posted to the queue and written by the worker, never
    // on the game's render thread or under s.cs (Requiem, C6 14:42:19-25:
    // our lines took 0.4-1.4 s each to write; DEFECT E).
    mgpu::lq::start();
    // R313: StartupTrace / DcompSafeMode keys, read once here (the same place the
    // journal and the stall watch read theirs - never in DllMain). Key absent:
    // one ini read, then every trace point is one relaxed load.
    mgpu::strace::init();
    const double r313_t_enter = mgpu::strace::now_ms();
    // The bridge's own chain raises this event on the bridge thread: the role follows the thread.
    const mgpu::strace::role r313_role = mgpu::strace::is_bridge_thread() ? mgpu::strace::R_BT : mgpu::strace::R_GT_SWAP;
    if (mgpu::strace::on())
        mgpu::strace::ev(r313_role, "init_swapchain-enter", resize ? "resize" : "init");
    mgpu::journal::init(MGPU_VERSION_STR " built " __DATE__ " " __TIME__);
    mgpu::gpu1::set_build_string(MGPU_VERSION_STR);   // R267
    mgpu::stallwatch::init();
    mgpu::fgmap::init();   // D2.0 NR step one: reads NRFrameFilter once; off = nothing
    if (swapchain != nullptr && !mgpu::strace::is_bridge_thread() && !mgpu::chain::own_call())   // R353: the game's chain, not ours (R369: nor our own live SetColorSpace1 on the pacing thread)
    {
        g_r353_game_chain.store(reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())), std::memory_order_relaxed);
        r353_note_colour_space(swapchain);
    }
    // DX11 probe: a D3D11 game swap chain only (the bridge's own chain is
    // D3D12). Reads Dx11Probe once; off = one ini read, then one load.
    if (swapchain != nullptr)
    {
        if (reshade::api::device *pd = swapchain->get_device())
        {
            if (pd->get_api() == reshade::api::device_api::d3d11)
            {
                const reshade::api::resource bb0 = swapchain->get_back_buffer(0);
                const reshade::api::resource_desc bd0 = pd->get_resource_desc(bb0);
                mgpu::dx11probe::init(
                    reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())),
                    reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())),
                    bd0.texture.width, bd0.texture.height, (unsigned)bd0.texture.format);
                // R227: the DX11 producer. Off unless DX11=1 (one ini read, then one
                // load). A second D3D11 chain after it is up is a rebuild.
                if (mgpu::dx11producer::on())
                    mgpu::dx11producer::on_chain_rebuilt(bd0.texture.width, bd0.texture.height,
                                                         (unsigned)bd0.texture.format);
                else
                    mgpu::dx11producer::init(
                        reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())),
                        reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())),
                        bd0.texture.width, bd0.texture.height, (unsigned)bd0.texture.format);
                // R231: the GAME's HWND for DirectComposition (V49), as the D3D12
                // path does below once the chain is proved to be the game's. On
                // D3D11 the proof is the producer being up on this chain. Without
                // this, TR-8 fell back to the bridge's own window ("the game's HWND
                // was never seen") and the NR output was not seen on screen.
                // R273: the game's HWND before anything latches the composition
                // mode - the gate now reads which card the window's display is on.
                if (mgpu::dx11producer::on()) { if (void *ghwnd0 = (void *)swapchain->get_hwnd()) mgpu::gpu1::set_game_hwnd(ghwnd0); }
                if (mgpu::dx11producer::on()) note_game_fullscreen(swapchain, "D3D11 game chain at init");   // R241d
                // R260: own Reflex on the D3D11 game chain. The same note the
                // D3D12 site makes once its chain is proved the game's; here
                // the proof is the producer being up on this chain (R231). The
                // NvAPI_D3D_* calls own_reflex makes take an IUnknown device
                // and are the same for D3D11 and D3D12. Off (one ini read)
                // unless OwnReflex=1; a rebuilt chain notes again (fresh settle).
                if (mgpu::dx11producer::on())
                {
                    mgpu::own_reflex::note_game_chain(
                        reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())),
                        reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
                    // R261: our GPU 1 device for OwnReflexDevice=gpu1|both (an
                    // AddRef'd reference; own_reflex releases it, at once when
                    // the key is not set).
                    void *g1 = nullptr;
                    if (mgpu::own_reflex::device_mode() != 0 && mgpu::gpu1::device_ref_for_reflex(&g1))
                        mgpu::own_reflex::note_gpu1_device(g1);
                }
                mgpu::mvec_census::init(bd0.texture.width, bd0.texture.height);   // R253: off unless MVecCensus=1
                if (mgpu::dx11producer::on() && mgpu::gpu1::dcomp_overlay_mode())
                {
                    if (void *ghwnd = (void *)swapchain->get_hwnd())
                        mgpu::gpu1::set_game_hwnd(ghwnd);
                }
            }
            else if (pd->get_api() == reshade::api::device_api::d3d12)
            {
                {   // R279: the texture census instrument, off unless TexCensus=1
                    const reshade::api::resource bb12 = swapchain->get_back_buffer(0);
                    const reshade::api::resource_desc bd12 = pd->get_resource_desc(bb12);
                    // R303: tex_census::init moved below, behind r280_game_chain. Called here
                    // for every D3D12 chain, the bridge's own 1280x720 one reset the census's
                    // scene size on Far Cry 6 (every report said 1280x720).
                    // R280: the virtual velocity target - off on MVecExtractOff=1 / MVecLearned=99, inert on a contract
                    // R280f: only on the GAME's D3D12 chain. SK-R1: on Skyrim (D3D11) the bridge's own
                    // D3D12 swapchain on GPU 1 (1280x720) armed it. A chain whose adapter is not the
                    // known game adapter is the bridge's; an unknown game adapter is not a reason to skip.
                    bool r280_game_chain = true;
                    {
                        mgpu::adapter::selection_result sel280;
                        mgpu::adapter::get_selection(sel280);
                        if (sel280.game_luid_known)
                            if (auto *d280 = reinterpret_cast<ID3D12Device *>(static_cast<uintptr_t>(pd->get_native())))
                            {
                                const LUID l280 = d280->GetAdapterLuid();
                                r280_game_chain = (l280.LowPart == sel280.game_luid.LowPart && l280.HighPart == sel280.game_luid.HighPart);
                            }
                    }
                    if (r280_game_chain)
                    {
                        mgpu::tex_census::init(reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())), bd12.texture.width, bd12.texture.height);   // R279/R303
                        mgpu::mvec_extract::init(reinterpret_cast<void *>(static_cast<uintptr_t>(pd->get_native())), bd12.texture.width, bd12.texture.height);
                    }
                    else
                    {   // R280g: never silent - a wrong provisional LUID would otherwise read as a title with no source
                        char l280[200];
                        snprintf(l280, sizeof l280, "[MGPU][R280] D3D12 chain %ux%u is not on the game's adapter (R280f): not armed here.", bd12.texture.width, bd12.texture.height);
                        mgpu::diag::info(l280);
                    }
                }
                // R277: the D3D12 tap key, read once per game chain. Off = 0.
                const int t = mgpu::gpu1::ui_ini_read("MVecTap", 0);
                g_mvec_tap12 = (t == 1 || t == 2) ? t : 0;
                if (g_mvec_tap12 != 0)
                    mgpu::diag::warn(g_mvec_tap12 == 2
                        ? "[MGPU][R277] MVecTap=2 on a D3D12 chain: the census candidate is copied at finish_effects when no barrier delivered it, before-state ASSUMED common. Off by default."
                        : "[MGPU][R277] MVecTap=1 on a D3D12 chain: the census candidate is copied at finish_effects when no barrier delivered it, before-state ASSUMED shader_resource. Off by default.");
            }
        }
    }
    mgpu::stallwatch::scope sw_sc(mgpu::stallwatch::S_SWAPCHAIN);
    // D1: the discovery map. Off (one load) unless Discovery=1.
    if (swapchain != nullptr)
        mgpu::discovery::on_swapchain(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())), true, resize);
    // The only place the bridge thread is started - see the note above
    // on_init_device. This event fires on the real render device, after
    // the probe cycles are over, so the thread is never alive inside an
    // add-on unload window. Started before on_swapchain so the thread is
    // already waiting when the selection is decided.
    mgpu::worker::ensure_started();
    // The swapchain's device is the authoritative game render device. Its
    // LUID overrides the provisional init_device value and runs the
    // one-shot selection (or a terminal refusal) - see adapter.cpp.
    mgpu::adapter::on_swapchain(swapchain, resize);

    // P9.1. The presented size, handed to the probe so its candidate size band
    // is a fraction of the user's resolution rather than a pixel count somebody
    // guessed. Read here and not at the first frame because a filter that is
    // wrong for the first few hundred resources is a filter that missed the
    // engine's startup allocations, which is when scene buffers are created.
    //
    // R33 DEFECT. THIS WAS UNFILTERED AND IT SILENTLY BROKE THE SIZE BAND.
    // init_swapchain fires for BOTH runtimes in this process, and the bridge's
    // own present chain is 1280x720. It came up after the game's, so the band
    // ended up a fraction of 1280x720 instead of the game's 2560x1440 - and
    // 1664x936 scene depth is 1.69x the area of 1280x720, which the band's
    // upper bound (1.05x) then REJECTS. The lane's candidates survived only
    // because they were catalogued before the bridge chain existed; anything
    // created after it was dropped, silently, and the R33 turn-open test that
    // asks in_scene_band per clear returned false for every frame of a whole
    // run. That is what a wrong filter looks like: not an error, an absence.
    //
    // The fix is the check note_frame twelve lines below has always had. When
    // the game's LUID is not yet known nothing is passed at all, which leaves
    // the band at its permissive fallback (w>=640 && h>=360) - being late with
    // the real size costs a few loose candidates; being wrong about it costs
    // the ones that matter.
    if (swapchain != nullptr)
    {
        if (reshade::api::device *sd = swapchain->get_device())
        {
            mgpu::adapter::selection_result ssel;
            mgpu::adapter::get_selection(ssel);
            bool sc_is_game = false;
            if (ssel.game_luid_known && sd->get_api() == reshade::api::device_api::d3d12)
            {
                if (auto *sd12 = reinterpret_cast<ID3D12Device *>(sd->get_native()))
                {
                    // SL1. Stored, not queried here: the census line wants
                    // both devices and this is the side that can see the
                    // game's. No reference is taken.
                    mgpu::slprobe::note_game_device(sd12);

                    const LUID sl = sd12->GetAdapterLuid();
                    sc_is_game = (sl.LowPart == ssel.game_luid.LowPart &&
                                  sl.HighPart == ssel.game_luid.HighPart);
                    // D1.5a: the latency probe takes the game's device and chain
                    // only here, where the chain is proved by LUID to be the
                    // game's. Off (one ini read, then one load) unless LatencyProbe=1.
                    if (sc_is_game)
                        mgpu::latprobe::note_game_chain(
                            sd12, reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
                    if (sc_is_game)   // U26: the same proved pair, for the latency line
                        u26_note_game(sd12, reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
                    // D2.0: own Reflex and the stall watch take the game's chain
                    // from the same LUID-proved site. Off: one ini read, then a load.
                    if (sc_is_game)
                    {
                        void *gch = reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native()));
                        mgpu::gpu1::note_game_d3d12();   // R282: one store; read once by the probe's scene-hold decision
                        mgpu::own_reflex::note_game_chain(sd12, gch);
                        {   // R261: same hand-over on the D3D12 site
                            void *g1 = nullptr;
                            if (mgpu::own_reflex::device_mode() != 0 && mgpu::gpu1::device_ref_for_reflex(&g1))
                                mgpu::own_reflex::note_gpu1_device(g1);
                        }
                        mgpu::stallwatch::note_game_chain(gch);
                        mgpu::journal::note_game_chain(gch);
                        mgpu::strace::note_game_device(sd12);   // R313: a store; read only by the record
                        mgpu::strace::note_game_chain(gch);     // R313: so on_present counts the GAME's presents only
                        if (mgpu::strace::on())
                            mgpu::strace::ev(mgpu::strace::R_GT_SWAP, "game-chain-proved", resize ? "resize" : "init");
                    }
                }
            }
            const reshade::api::resource bb = swapchain->get_back_buffer(0);
            // V49. The GAME's HWND, for DirectComposition to bind a topmost
            // visual to. Taken HERE because this is the one place that has
            // already proved, by LUID, that this swapchain is the game's and
            // not the bridge's own - so it is authoritative rather than a
            // window we went looking for.
            //
            // GATED. In mode 0 not one instruction of this runs: the ini read
            // is the whole cost of the ghost existing, and that read is the
            // same one the present chain and the window creation already do.
            if (sc_is_game) { if (void *ghwnd0 = (void *)swapchain->get_hwnd()) mgpu::gpu1::set_game_hwnd(ghwnd0); }   // R273: before the latch
            if (sc_is_game) note_game_fullscreen(swapchain, resize ? "D3D12 game chain at resize" : "D3D12 game chain at init");   // R241d
            if (sc_is_game && mgpu::gpu1::dcomp_overlay_mode())
            {
                if (void *ghwnd = (void *)swapchain->get_hwnd())
                    mgpu::gpu1::set_game_hwnd(ghwnd);
            }

            if (sc_is_game && bb.handle != 0)
            {
                const reshade::api::resource_desc bd = sd->get_resource_desc(bb);
                mgpu::probe::note_scene_size(bd.texture.width, bd.texture.height);
            }
        }
    }

    // P9.1. The probe's one-shot init, here rather than in DllMain: this is a
    // render thread with the loader lock released, so the ini read is a plain
    // file read and register_event is on the thread ReShade raises events on.
    // Guarded because init_swapchain fires again on resize, and re-reading the
    // ini there would silently undo a toggle made in the overlay.
    {
        static bool probe_started = false;
        if (!probe_started)
        {
            probe_started = true;

            // ---- R78: INSTALL THE HOOK BEFORE THE FIRST set_mode ----
            //
            // The only ordering requirement in this block. The probe LATCHES
            // its mvec lane on when a hook is installed, and that latch is
            // read INSIDE set_mode - so a hook installed afterwards would
            // leave the lane at whatever the ini asked for, and the latch
            // would not take effect until the next mode change, which may
            // never come.
            //
            // Unconditional, and deliberately not gated on the ini here: that
            // would mean reading the same key in two files and being able to
            // disagree with ourselves about it. The hook is inert unless
            // MVec=3 and the stream is armed.
            mgpu::probe::set_mvec_hook(&mgpu_mvec_transport_hook);

            mgpu::probe::set_mode(mgpu::probe::mode_from_ini());
            if (mgpu::t119::sltags_capture() != 0)   // R300d: key absent = SLT1 stays observer-only
                mgpu::sltags::set_mvec_capture(&mgpu_tagged_mvec_capture_hook);
            mgpu::depthsrc::init();   // R376: reads DepthSource. Key absent = nothing installed, mode 0
            mgpu::slcam::init();      // R379: reads FGCamera. Key absent = nothing installed
            mgpu::altffx::init();     // R381: reads FfxHook. Key absent = nothing installed
            if (mgpu::depthsrc::present())
                mgpu::sltags::set_depth_capture(&mgpu::depthsrc::on_sl_tag);

            // ---- R101: THE NGX TAP, INSTALLED ON THE SAME ONE-SHOT ----
            //
            // After mode_from_ini, because that call is what parses the ini
            // and therefore what Calib= has been read by. Installing here
            // rather than in DllMain matters for the same reason the probe's
            // init does: the loader lock is released on this thread, and
            // walking every module's import table under the loader lock is
            // how you deadlock a game at startup.
            //
            // Calib=0 returns immediately and touches nothing.
            // R377: NgxHook=1 asks for the alternative route INSTEAD of the two install rungs (one route per
            // session). Key absent: init reads mgpu.ini once, wanted() is false and install runs as before.
            mgpu::altngx::init(mgpu::probe::calib_mode());
            if (!mgpu::altngx::wanted())
                mgpu::calibrator::install(mgpu::probe::calib_mode());
            mgpu::calibrator::set_jitter_mode(mgpu::probe::jitter_mode());

            // R106. The SAME transport hook the probe uses - one copy path,
            // two possible triggers, so the two can be compared directly
            // instead of being two different pieces of code.
            mgpu::calibrator::set_mvec_hook(&mgpu_mvec_eval_hook);   // the same copy, marked as the one at the DLSS call
            mgpu::calibrator::set_mvec_hook_d3d11(&mgpu_mvec_transport_hook_d3d11);   // R232
            mgpu::calibrator::set_eval_copy(mgpu::probe::eval_copy_mode());
            mgpu::calibrator::set_sf_path(mgpu::probe::sf_path_mode());   // R180
        }
    }
    if (mgpu::strace::on())   // R313
    {
        char r313d[96];
        snprintf(r313d, sizeof r313d, "%.2f ms inside the handler", mgpu::strace::now_ms() - r313_t_enter);
        mgpu::strace::ev(r313_role, "init_swapchain-exit", r313d);
    }
}

// ---- P1.6: what is actually painted on each runtime ----
//
// INCIDENT 6, and the cheapest one to have prevented. The bridge window showed
// the neural output with the colours destroyed - psychedelic banding over
// black - and three separate code hypotheses were formed and shipped against
// it. None was the cause. gpu1.ini, the preset ReShade assigns to the BRIDGE
// runtime, still carried "Techniques=Lumenite_QuantMotion@lumenite_QuantMotion.fx"
// with "DEBUG_FLOW=1" from an earlier debugging session. A motion-flow debug
// view was being drawn on top of every neural frame, and nothing in any log
// said so.
//
// The instrument could not see the one thing that was wrong, because the run
// CONFIGURATION - which preset each runtime loaded, and which techniques it
// enabled - was never recorded anywhere. A bisect run under a contaminated
// preset returns a confident, correctly-formatted, wrong answer, which is the
// section 00 failure shape exactly.
//
// So both runtimes now state, once each, the preset they loaded and every
// technique enabled in it. After this, "something was painted over the output"
// is a line in the log rather than a hypothesis about our code.
//
// The technique list is not read on the first event: at that point effects may
// still be compiling and an empty list would be recorded as "nothing enabled",
// which is the same wrong answer in a different costume. The read is retried
// until the runtime enumerates at least one technique, and if it never does,
// THAT is said explicitly instead.
namespace
{
    struct preset_probe
    {
        bool done = false;
        unsigned attempts = 0;
        char names[900] = {};
        size_t used = 0;
        unsigned enabled = 0;
        unsigned total = 0;

        // ---- R137: THE TECHNIQUE LANE, WHICH WAS DOCUMENTED AND NEVER EMITTED ----
        //
        // assets/README.txt has told users since 0.2.0 to check a line reading
        //
        //   [MGPU][R53] TECHNIQUE LANE: ... TAP = ON
        //
        // and to treat TAP = ABSENT as "mgpu_depth_tap.fx is not in the shader
        // path or failed to compile, and with Depth=1 the bridge will never
        // arm". THAT LINE HAS NEVER EXISTED. It appears in no log this project
        // has collected - not 007 First Light on either driver, not Lunar
        // Eclipse, not Resonance. A user was asked for it twice during issue 15
        // triage and answered, correctly, with ReShade's own "Successfully
        // compiled" message, because that was the only evidence available to
        // him. Compiled is not enabled, and enabled is not "ReShade bound a
        // depth buffer" - three different claims, and the log could only make
        // the first.
        //
        // The enumeration needed to answer it was already here: P1.6 walks
        // every technique with its effect name. It was only ever asked which
        // ones were ENABLED, and it discarded everything else.
        //
        // THREE STATES, NOT TWO. The README described ON and ABSENT. OFF is
        // real and is a different fault: the add-on enables this technique
        // itself, so present-but-off means that did not happen, which is a
        // bridge problem rather than an install problem. Collapsing it into
        // ABSENT would send the reader to re-check a file that is already in
        // the right place.
        bool tap_present = false;
        bool tap_enabled = false;
    };

    // The effect that carries the depth tap. Matched on the effect name rather
    // than the technique name because the technique can be renamed inside the
    // file without the install instructions changing.
    constexpr const char *TAP_EFFECT = "mgpu_depth_tap";

    void technique_cb(reshade::api::effect_runtime *rt,
                      reshade::api::effect_technique tech, void *user)
    {
        preset_probe *p = static_cast<preset_probe *>(user);
        ++p->total;

        // R137. The effect name is read for EVERY technique now, enabled or
        // not. The tap has to be findable while it is switched off - that is
        // the state the old two-valued line could not express - and the early
        // return below used to discard the name before anything looked at it.
        char tn[128] = {}; size_t tns = sizeof tn - 1;
        rt->get_technique_name(tech, tn, &tns);
        char en[128] = {}; size_t ens = sizeof en - 1;
        rt->get_technique_effect_name(tech, en, &ens);

        const bool is_tap = (std::strstr(en, TAP_EFFECT) != nullptr) ||
                            (std::strstr(tn, TAP_EFFECT) != nullptr);
        if (is_tap)
        {
            p->tap_present = true;
            if (rt->get_technique_state(tech)) p->tap_enabled = true;
        }

        if (!rt->get_technique_state(tech)) return;
        ++p->enabled;

        const int wrote = snprintf(p->names + p->used, sizeof p->names - p->used,
                                   "%s%s@%s", (p->used != 0) ? ", " : "", tn, en);
        if (wrote > 0 && (size_t)wrote < sizeof p->names - p->used)
            p->used += (size_t)wrote;
    }

    // R142. Where OUR mgpu_depth_tap.fx actually is. The add-on sits beside
    // dxgi.dll, which sits beside the executable, so the add-on's folder is
    // also the game's - and the shipped layout puts the tap under
    // reshade-shaders\Shaders\ inside it. Derived rather than assumed,
    // because the whole point of [R142] is to print a path the reader can
    // compare against their own.
    //
    // Never writes anything. Returns false if the module path cannot be split,
    // and the caller prints that rather than an empty string that would read
    // as a real answer.
    bool tap_shader_dir(char *out, size_t out_n)
    {
        if (out == nullptr || out_n < 8) return false;
        out[0] = '\0';

        wchar_t mod[MAX_PATH * 2] = {};
        const DWORD n = GetModuleFileNameW(mgpu::module_handle(), mod, MAX_PATH * 2);
        if (n == 0 || n >= MAX_PATH * 2) return false;

        wchar_t *slash = wcsrchr(mod, L'\\');
        if (slash == nullptr) return false;
        *(slash + 1) = L'\0';

        char dir[MAX_PATH * 2] = {};
        if (WideCharToMultiByte(CP_UTF8, 0, mod, -1, dir, (int)sizeof dir,
                                nullptr, nullptr) == 0)
            return false;

        snprintf(out, out_n, "%sreshade-shaders\\Shaders\\", dir);
        return out[0] != '\0';
    }

    // `tag` is "GAME" or "BRIDGE". Two independent probes, because the two
    // runtimes load different presets and either one can change what is on
    // screen.
    void log_preset_once(reshade::api::effect_runtime *runtime, const char *tag,
                         preset_probe &p)
    {
        if (p.done) return;
        ++p.attempts;

        p.used = 0; p.enabled = 0; p.total = 0; p.names[0] = '\0';
        runtime->enumerate_techniques(nullptr, technique_cb, &p);

        // Still compiling: say nothing yet rather than record an empty list as
        // a fact. 900 events is roughly fifteen seconds at 60 fps, comfortably
        // past shader compilation on this rig.
        if (p.total == 0 && p.attempts < 900) return;
        p.done = true;

        char preset[512] = {}; size_t ps = sizeof preset - 1;
        runtime->get_current_preset_path(preset, &ps);

        char line[1600];
        if (p.total == 0)
            snprintf(line, sizeof line,
                     "[MGPU][P1.6] %s runtime preset=\"%s\" - NO TECHNIQUES ENUMERATED after %u "
                     "frames. Either the preset is empty or its effects failed to compile. "
                     "Nothing is being drawn on this runtime.",
                     tag, preset, p.attempts);
        else
            snprintf(line, sizeof line,
                     "[MGPU][P1.6] %s runtime preset=\"%s\" | %u of %u techniques ENABLED%s%s. "
                     "This line exists because a stale gpu1.ini once drew a motion-flow debug "
                     "view over the neural output and three code hypotheses were spent on it. "
                     "If anything unexpected is listed here, what is on screen is not what this "
                     "add-on produced.",
                     tag, preset, p.enabled, p.total,
                     (p.enabled != 0) ? ": " : "",
                     (p.enabled != 0) ? p.names : "");
        mgpu::diag::info(line);

        // ---- R137 / R142: THE LINE THE README HAS ALWAYS PROMISED ----
        //
        // Emitted per runtime, right after P1.6, from the same enumeration.
        //
        // R142. UNTIL 0.2.3 THIS LINE DID NOT SAY WHICH RUNTIME GOVERNS DEPTH,
        // and that cost a user several days. Both lines print. The BRIDGE one
        // called its own OFF state "a bridge fault" - which it is not, because
        // the bridge runtime has no depth buffer to tap and its tap state
        // cannot affect whether anything arms - so the reader chased the
        // runtime that cannot matter while the GAME line sat beside it holding
        // the real answer. Every branch now names its runtime and what that
        // runtime governs.
        const bool is_game_rt = (std::strcmp(tag, "GAME") == 0);
        const char *tap = p.tap_present ? (p.tap_enabled ? "ON" : "OFF")
                                        : "ABSENT";

        // R145. THE PUSH THAT USED TO BE HERE IS GONE, AND THIS NOTE IS WHY.
        //
        // R142 sent the idle screen its tap state from this spot. It is the
        // wrong spot: log_preset_once is one-shot on p.done and fires at the
        // FIRST non-empty enumeration, which is before probe::tech_scan has
        // had a chance to self-enable the technique. Measured 2026-09-16 on
        // Resonance - [R53] below printed TAP = OFF for a tap that was
        // present, compiled and working, and the screen would have shown
        // ERROR 203 for the whole session on the strength of it.
        //
        // The live value is pushed every frame from on_finish_effects instead,
        // beside the depth_source() call that maintains it. The R53 line here
        // still reports this snapshot, because a snapshot is the honest thing
        // for a line that says "at the moment the effects settled".

        char t53[2200];   // R142: longest branch measured at 743 with the prefix.
        snprintf(t53, sizeof t53,
                 "[MGPU][R53] TECHNIQUE LANE: %s runtime | %u technique(s) enumerated | "
                 "TAP = %s. %s%s",
                 tag, p.total, tap,
                 is_game_rt
                     ? "THIS IS THE RUNTIME THAT GOVERNS DEPTH - it owns the game's depth "
                       "buffer, and mgpu_depth_tap.fx can only supply depth from here. "
                     : "THIS RUNTIME DOES NOT GOVERN DEPTH. The bridge has no depth buffer "
                       "to tap, the add-on's self-enable deliberately does not run here, and "
                       "nothing this line says about the tap can affect whether the stream "
                       "arms. It is printed so a reader can see it was checked, not because "
                       "it is a fault. ",
                 p.tap_present
                     ? (p.tap_enabled
                            ? "mgpu_depth_tap.fx is compiled AND its technique is enabled. "
                              "THIS DOES NOT PROVE DEPTH IS BOUND: the tap keeps ReShade's "
                              "depth buffer alive, and whether ReShade picked the right one "
                              "is a separate question the [R63] line answers."
                            : "mgpu_depth_tap.fx IS present and compiled, and its technique "
                              "is SWITCHED OFF. R191: THIS DOES NOT PREDICT WHETHER DEPTH "
                              "BINDS AND IT IS NOT A FAULT. Runs that transport depth on "
                              "every frame read OFF here - Battlefield 6 and RoboCop Rogue "
                              "City both did, with arm held 0 frames and zero invalid seals. "
                              "This line was previously worded as though present-but-off on "
                              "the GAME runtime meant the self-enable had failed; it was "
                              "chased as the cause on three separate triages in one week and "
                              "was the cause of none of them. [R63] is the line that says "
                              "whether depth is bound. On the bridge runtime OFF is the "
                              "shipped state - gpu1.ini ships with an empty Techniques= on "
                              "purpose.")
                     : "NO technique from mgpu_depth_tap.fx was enumerated on this runtime. "
                       "DO NOT ASSUME THE FILE IS MISSING - the more common cause by far is "
                       "that this runtime's EffectSearchPaths does not reach the folder the "
                       "file is in. The [R142] line below prints both paths. R137: this line "
                       "did not exist before 0.2.3, so a log without it is an older build "
                       "and not a missing tap.");
        mgpu::diag::info(t53);

        // ---- R142: READ THEIR CONFIG AND SAY WHAT IS ACTUALLY WRONG ----
        //
        // READ ONLY, AND THAT IS A DECISION RATHER THAN A LIMITATION. A
        // working ReShade.ini belongs to the user and this project does not
        // rewrite it behind their back. What this removes is the guesswork
        // from the fault that has cost the most support time: the GAME runtime
        // searching a folder the tap is not in, while the file sits exactly
        // where the install guide put it.
        //
        // Runs only when the GAME runtime came up without the tap, so a
        // healthy install pays one strcmp for it and nothing else.
        if (is_game_rt && !p.tap_present)
        {
            char paths[1024] = {};
            size_t pn = sizeof paths - 1;
            const bool got = reshade::get_config_value(runtime, "GENERAL",
                                                       "EffectSearchPaths", paths, &pn);

            char want[MAX_PATH * 2] = {};
            const bool know = tap_shader_dir(want, sizeof want);

            // Worst case measured at ~2250: 700 of fixed text plus a 1023-byte
            // path list plus a 520-byte folder. Sized past it rather than to
            // it, because the one line that explains the whole fault is the
            // last line that should ever truncate.
            char r142[3400];
            snprintf(r142, sizeof r142,
                     "[MGPU][R142] ERROR 204 - THE GAME RUNTIME CANNOT SEE THE TAP. Its "
                     "EffectSearchPaths = %s | mgpu_depth_tap.fx ships at %s | THE FIX: add "
                     "that folder to EffectSearchPaths in the ReShade.ini beside the game "
                     "executable and relaunch - for a default install that is "
                     "EffectSearchPaths=.\\reshade-shaders\\Shaders\\** (and the matching "
                     "TextureSearchPaths). WHY THIS IS NOT \"the file is missing\": the "
                     "BRIDGE runtime loads the same file through its own ReShade2.ini and is "
                     "unaffected, so every other line in this log looks healthy. Depth can "
                     "only come from the GAME runtime. With Depth=1 the stream holds at the "
                     "arm from here - it will not crash, it will not stop the game, and it "
                     "will not say anything further. The bridge window shows ERROR 204.",
                     got ? paths : "(could not be read)",
                     know ? want : "(could not resolve the add-on's folder)");
            mgpu::diag::error(r142);
        }
    }
}

// ---- T1.17 (Dom; PanelStats=1 only): CPU present cadence of the GAME swapchain ----
// Not GPU1 jobs, not GPU latency. No timestamps, fences or waits. Adapted for 0.3.1: the game's LUID is
// cached once adapter selection knows it, so the selection mutex is not taken on every present (the P7.10
// note in adapter.cpp keeps present-path callers off that lock).
static std::atomic<long>     g_t119_luid_lo{0};
static std::atomic<long>     g_t119_luid_hi{0};
static std::atomic<bool>     g_t119_luid_known{false};
static bool t119_is_game_d3d12(reshade::api::swapchain *sc)
{
    if (sc == nullptr) return false;
    reshade::api::device *dev = sc->get_device();
    if (dev == nullptr || dev->get_api() != reshade::api::device_api::d3d12) return false;
    auto *native = reinterpret_cast<ID3D12Device *>(dev->get_native());
    if (native == nullptr) return false;
    if (!g_t119_luid_known.load(std::memory_order_acquire))
    {
        mgpu::adapter::selection_result sel;
        mgpu::adapter::get_selection(sel);
        if (!sel.game_luid_known) return false;
        g_t119_luid_lo.store((long)sel.game_luid.LowPart, std::memory_order_relaxed);
        g_t119_luid_hi.store(sel.game_luid.HighPart, std::memory_order_relaxed);
        g_t119_luid_known.store(true, std::memory_order_release);
    }
    const LUID l = native->GetAdapterLuid();
    return (long)l.LowPart == g_t119_luid_lo.load(std::memory_order_relaxed) &&
           l.HighPart == g_t119_luid_hi.load(std::memory_order_relaxed);
}
static std::atomic<double> g_t117_present_fps{0.0};
static std::atomic<double> g_t117_present_ms{0.0};
static std::atomic<unsigned long long> g_t117_present_samples{0};
static std::atomic<long long> g_t117_window_start{0};
static std::atomic<unsigned> g_t117_window_frames{0};
static std::atomic<unsigned> g_t117_report_windows{0};
static void t117_count_game_present(reshade::api::swapchain *sc)
{
    if (!t119_is_game_d3d12(sc)) return;
    LARGE_INTEGER t, frequency;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&frequency);
    long long start = g_t117_window_start.load(std::memory_order_relaxed);
    if (!start) {
        g_t117_window_start.compare_exchange_strong(start, t.QuadPart, std::memory_order_relaxed);
        return;
    }
    g_t117_window_frames.fetch_add(1, std::memory_order_relaxed);
    const double elapsed = double(t.QuadPart - start) / double(frequency.QuadPart);
    if (elapsed < 1.0) return;
    if (!g_t117_window_start.compare_exchange_strong(start, t.QuadPart, std::memory_order_relaxed)) return;
    const unsigned frames = g_t117_window_frames.exchange(0, std::memory_order_relaxed);
    if (!frames) return;
    const double fps = frames / elapsed;
    g_t117_present_fps.store(fps, std::memory_order_relaxed);
    g_t117_present_ms.store(1000.0 / fps, std::memory_order_relaxed);
    g_t117_present_samples.fetch_add(frames, std::memory_order_relaxed);
    const unsigned windows = g_t117_report_windows.fetch_add(1, std::memory_order_relaxed) + 1;
    if (windows % 10 == 0)
    {
        char report[256];
        std::snprintf(report, sizeof(report), "[MGPU][R300l] GAME PRESENT cadence %.2f FPS | %.3f ms/present | window_frames=%u | window_seconds=%.3f (CPU cadence, NOT GPU latency)", fps, 1000.0 / fps, frames, elapsed);
        mgpu::diag::info(report);
    }
}

// ---- T1.1 (Dom; a FrameCap line present, value 20..500): synchronized whole-game frame cap ----
// Paces the GAME present, never the GPU1 worker by itself: a GPU1-only cap would manufacture the frame-age
// problem the control is meant to test. Sleeps on the present thread by design (like OwnReflex). The value
// comes from t119_keys (the ini at init, then the panel), not from a file read per present.
static void mgpu_frame_cap_tick(reshade::api::swapchain *swapchain)
{
    const int cap = mgpu::t119::frame_cap();
    if (cap < 20 || cap > 500) return;
    if (!t119_is_game_d3d12(swapchain)) return;
    using clock = std::chrono::steady_clock;
    static clock::time_point next{};
    static int last_cap = 0;
    const auto now = clock::now();
    const auto period = std::chrono::duration<double>(1.0 / (double)cap);
    if (last_cap != cap || next.time_since_epoch().count() == 0 || now > next + period * 4)
    {
        next = now;
        last_cap = cap;
    }
    next += std::chrono::duration_cast<clock::duration>(period);
    const auto coarse = next - std::chrono::microseconds(500);
    if (coarse > clock::now()) std::this_thread::sleep_until(coarse);
    while (clock::now() < next) YieldProcessor();
}

// ---- U2 (local build; FrameCapSync=N, 1..8): the game presents once per N refreshes of the display ----
// FrameCap paces the game from a number on the CPU's clock. With frame generation the picture is shown on the DISPLAY's
// clock, and N frames per game frame fit it only when the game runs at exactly refresh / N: one frame per second too
// many or too few is a frame left out or shown twice every second. This paces the same present from DWM's vblank
// clock instead: the step is N refresh periods, and each target is pulled an eighth of the way onto the vblank grid,
// so the rate is the display's own and cannot drift. A frame that is late is never made to wait for the next refresh
// (that would halve the rate of a game that misses the step by a little): it goes at once and the count starts from it.
// Returns false when the display's clock cannot be read (the caller falls back to FrameCap).
static bool mgpu_frame_cap_sync_tick(reshade::api::swapchain *swapchain, int n)
{
    if (n < 1 || n > 8) return false;
    if (!t119_is_game_d3d12(swapchain)) return true;
    long long vb = 0, per = 0, fq = 0;
    if (!mgpu::fginstr::vblank_qpc(vb, per, fq) || per <= 0 || fq <= 0) return false;
    // Only while frame generation is handing over in-between frames. A menu, a loading screen or a title with frame
    // generation off has one frame per game frame to show, so there the step is ONE refresh (the display's own rate).
    static unsigned long long plain = 0ull;
    if (!mgpu::fg::generating_recently()) { n = 1; ++plain; }
    static long long next = 0;
    static HANDLE timer = nullptr;
    static unsigned long long waited = 0ull, late = 0ull, frames = 0ull;
    static long long win_t0 = 0;
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    const long long step = per * (long long)n;
    if (next == 0 || q.QuadPart > next + step * 4 || q.QuadPart < next - step * 4) next = q.QuadPart - step;   // the first frame, or after a stall
    long long target = next + step;
    long long off = (target - vb) % per;            // where the target sits against the vblank grid
    if (off < 0) off += per;
    if (off > per / 2) off -= per;                  // -per/2 .. per/2
    target -= off / 8;
    if (q.QuadPart >= target)
    {
        ++late;
        next = q.QuadPart;
    }
    else
    {
        ++waited;
        const long long coarse = target - fq / 1000;   // the timer to within 1 ms, the rest on the counter
        if (coarse > q.QuadPart)
        {
            if (timer == nullptr)
            {
                timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
                if (timer == nullptr) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
            LARGE_INTEGER due{};
            due.QuadPart = -((coarse - q.QuadPart) * 10000000ll / fq);
            if (timer != nullptr && due.QuadPart < 0 && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                (void)WaitForSingleObject(timer, 100);
        }
        for (;;)
        {
            QueryPerformanceCounter(&q);
            if (q.QuadPart >= target) break;
            YieldProcessor();
        }
        next = target;
    }
    if (win_t0 == 0) win_t0 = q.QuadPart;
    if (++frames >= 1200ull)
    {
        const double secs = (double)(q.QuadPart - win_t0) / (double)fq;
        char l[600];
        snprintf(l, sizeof l, "[MGPU][U2] FrameCapSync=%d, last %llu game presents: display period %.3f ms (%.2f Hz), step %.3f ms (%.2f fps) | "
                 "game presents per second in this window %.2f | presents that waited for their step %llu | presents that were "
                 "LATE for it (the game was slower than the step; not held) %llu | presents paced at ONE refresh because no "
                 "in-between frames were being handed over (menu, loading) %llu.",
                 mgpu::t119::frame_cap_sync(), frames, (double)per * 1000.0 / (double)fq, (double)fq / (double)per, (double)step * 1000.0 / (double)fq,
                 (double)fq / (double)step, (secs > 0.0) ? (double)frames / secs : 0.0, waited, late, plain);
        mgpu::diag::info(l);
        frames = 0ull; waited = 0ull; late = 0ull; plain = 0ull; win_t0 = q.QuadPart;
    }
    return true;
}

// ---- U23 (local build; FGLock=1, the panel's "Lock the multiplier"): the game is held at the rate the multiplier fits ----
// With FGPace=5 a pair gets as many frames as fit at the display's shortest spacing. A game that runs a little faster
// than (top rate / multiplier) gets one frame fewer, a little slower gets them all - so around that rate the picture
// goes between 2x and 3x. The lock holds the game at top rate / (multiplier x 1.04): 4 percent under the edge, which
// is where the count in fg_pace.hpp (vrr_count: up at 1.03, down at 1.01) stays at the full number.
// Only while in-between frames are being handed over: a menu or a loading screen is not held (it shows the game's own
// frames, MenuBypass). FrameCap / FrameCapSync, when set, are used instead of this.
static std::atomic<int> g_u23_lock{-1};        // -1 = not read from the file yet, 0 off, 1 on, 2 auto (U32)
static std::atomic<int> g_u23_step_us{0};      // the step in use, for the panel (0 = not holding)
// ---- U32 (local build; FGLock=2, the panel's "Auto"): the lock picks the multiplier itself ----
// One file for every game: a title that runs 40 fps wants 3x (held at 38.5), one that runs 70 wants 2x (held at 57.7),
// and FGLock=1 needed the multiplier set per game. With 2 the lock starts at 2x (real frames first) and goes UP one
// step, as far as the file's FGMulti, when the game falls well short of the rate it is held at: two windows of 1.5 s
// in a row more than 12 percent slower than the step (at 2x: under 51.5 fps, where 3x fills the display and 2x does
// not). It goes DOWN one step when the game's own frame time is within 3 percent of the faster step - taken from the
// driver's Reflex report when the game sends one (GPU render time and simulation; the same read-only call the latency
// figure uses; "render submit" is not used, the lock's own wait sits inside it), else from the time the game spends
// between two presents, which is optimistic on a GPU-bound title. So a step down is a TRIAL: two windows at the faster
// rate, kept when the game holds it to within 6 percent, undone otherwise, and the next trial waits twice as long
// (15 s .. 5 min). Cyberpunk 2077 at 56 fps (2026-11-24): the first build stayed at 3x (38.5 real frames, 115 shown)
// where 2x gives 56 real frames and 112 shown - hence the start at 2x and the 3 percent.
static std::atomic<int> g_u32_cap{-1};         // FGMulti as the file has it: the most auto may use (-1 = not read yet)
static std::atomic<int> g_u32_trial{0};        // 1 while a step down is on trial, for the panel
static std::atomic<int> g_u32_restart{1};      // 1 = auto starts over at 2x (the start of the session, and when Auto is picked)
static int u32_reflex_frame_us();              // defined after the U26 state: the game's frame time from its Reflex report, 0 = none
static int u32_cap_get()
{
    int v = g_u32_cap.load(std::memory_order_relaxed);
    if (v < 0)
    {
        char w[16] = {};
        mgpu::gpu1::ui_ini_read_word("FGMulti", w, sizeof w);
        v = (w[0] >= '2' && w[0] <= '4' && w[1] == 0) ? (w[0] - '0') : 2;
        int expect = -1;
        (void)g_u32_cap.compare_exchange_strong(expect, v, std::memory_order_relaxed);
        v = g_u32_cap.load(std::memory_order_relaxed);
    }
    return v;
}
static int u23_lock_get()
{
    int v = g_u23_lock.load(std::memory_order_relaxed);
    if (v < 0)
    {
        char w[16] = {};
        mgpu::gpu1::ui_ini_read_word("FGLock", w, sizeof w);
        v = (w[0] == '1') ? 1 : ((w[0] == '2') ? 2 : 0);
        int expect = -1;
        (void)g_u23_lock.compare_exchange_strong(expect, v, std::memory_order_relaxed);
        v = g_u23_lock.load(std::memory_order_relaxed);
    }
    return v;
}
// microseconds between two game frames for this multiplier and shortest spacing (0 = no lock possible)
static int u23_step_us(int mult, int pmin_us)
{
    if (mult < 2 || mult > 4 || pmin_us <= 0) return 0;
    return (int)((double)pmin_us * (double)mult * 1.04 + 0.5);
}
// U32: called once per held game present (game's present thread only). `q` is the counter at entry, `exit_q` the
// counter when the previous tick returned (0 = none). Changes the multiplier through fg::ui_set(10, m).
static void u32_auto_reset(long long *last_q, long long *win_t0, long long *win_sum, unsigned *win_n)
{
    *last_q = 0; *win_t0 = 0; *win_sum = 0; *win_n = 0u;
}
static void u32_auto(long long q, long long fq, long long exit_q, int pmin_us, bool reset)
{
    static long long last_q = 0, win_t0 = 0, win_sum = 0, next_trial = 0;
    static unsigned win_n = 0u, slow_wins = 0u, trial_wins = 0u;
    static double busy_us = 0.0;
    static bool trial = false;
    static int backoff_s = 15;
    if (reset) { u32_auto_reset(&last_q, &win_t0, &win_sum, &win_n); return; }
    if (fq <= 0 || pmin_us <= 0) return;
    if (last_q == 0 || q - last_q > fq / 4)
    {   // the first held present, or after a stall / a menu: the window starts again
        u32_auto_reset(&last_q, &win_t0, &win_sum, &win_n);
        last_q = q; win_t0 = q;
        if (next_trial == 0) next_trial = q + fq * 3;
        return;
    }
    win_sum += q - last_q; ++win_n;
    last_q = q;
    if (exit_q != 0 && q > exit_q)
    {
        const double b = (double)(q - exit_q) * 1000000.0 / (double)fq;
        busy_us = (busy_us <= 0.0) ? b : busy_us + (b - busy_us) / 16.0;
    }
    if (g_u32_restart.exchange(0, std::memory_order_relaxed) != 0)
    {   // the start of the session in Auto, or Auto just picked: from 2x, the first look at a slower step after 3 s
        if (mgpu::fg::ui_get(10) > 2) (void)mgpu::fg::ui_set(10, 2);
        trial = false; g_u32_trial.store(0, std::memory_order_relaxed);
        slow_wins = 0u; backoff_s = 15; next_trial = q + fq * 15;
        win_t0 = q; win_sum = 0; win_n = 0u;
        mgpu::diag::info("[MGPU][U32] FGLock=2: starting at 2x; a higher multiplier follows if the game runs well under the 2x rate.");
        return;
    }
    if (q - win_t0 < fq * 3 / 2 || win_n < 8u) return;
    const double mean_us = (double)win_sum * 1000000.0 / ((double)fq * (double)win_n);
    win_t0 = q; win_sum = 0; win_n = 0u;
    int cap = u32_cap_get();
    const int armed = mgpu::fg::ui_get(11);
    if (cap > armed) cap = armed;
    if (cap < 2) cap = 2;
    const int cur = mgpu::fg::ui_get(10);
    const int step_cur = u23_step_us(cur, pmin_us);
    char l[420];
    if (cur > cap)
    {
        (void)mgpu::fg::ui_set(10, cap);
        trial = false; g_u32_trial.store(0, std::memory_order_relaxed);
        return;
    }
    if (step_cur <= 0) return;
    if (trial)
    {
        if (++trial_wins < 2u) return;        // the first window after the change is not judged
        trial = false; g_u32_trial.store(0, std::memory_order_relaxed);
        if (mean_us <= (double)step_cur * 1.06)
        {
            backoff_s = 15;
            snprintf(l, sizeof l, "[MGPU][U32] FGLock=2: %dx kept - the game holds %.2f ms a frame against the step of %.2f ms (%.1f fps in play).",
                     cur, mean_us / 1000.0, (double)step_cur / 1000.0, 1000000.0 / (double)step_cur);
            mgpu::diag::info(l);
        }
        else
        {
            backoff_s = (backoff_s * 2 > 300) ? 300 : backoff_s * 2;
            next_trial = q + fq * (long long)backoff_s;
            if (cur < cap) (void)mgpu::fg::ui_set(10, cur + 1);
            snprintf(l, sizeof l, "[MGPU][U32] FGLock=2: back to %dx - at %dx the game ran %.2f ms a frame against the step of %.2f ms. "
                     "The next trial is in %d s.", (cur < cap) ? cur + 1 : cur, cur, mean_us / 1000.0, (double)step_cur / 1000.0, backoff_s);
            mgpu::diag::info(l);
        }
        slow_wins = 0u;
        return;
    }
    if (cur < cap && mean_us > (double)step_cur * 1.12)
    {
        if (++slow_wins >= 2u)
        {
            slow_wins = 0u;
            backoff_s = (backoff_s * 2 > 300) ? 300 : backoff_s * 2;
            next_trial = q + fq * (long long)backoff_s;
            (void)mgpu::fg::ui_set(10, cur + 1);
            snprintf(l, sizeof l, "[MGPU][U32] FGLock=2: %dx -> %dx - the game ran %.2f ms a frame for 3 s, the step of %dx is %.2f ms "
                     "(the display would stay well under its top rate). The next trial of %dx is in %d s.",
                     cur, cur + 1, mean_us / 1000.0, cur, (double)step_cur / 1000.0, cur, backoff_s);
            mgpu::diag::info(l);
        }
        return;
    }
    slow_wins = 0u;
    if (cur > 2 && q >= next_trial)
    {
        const int step_dn = u23_step_us(cur - 1, pmin_us);
        const int rf = u32_reflex_frame_us();
        const double est = (rf > 0) ? (double)rf : busy_us;
        if (step_dn > 0 && est > 0.0 && est <= (double)step_dn * 1.03)
        {
            (void)mgpu::fg::ui_set(10, cur - 1);
            trial = true; trial_wins = 0u; g_u32_trial.store(1, std::memory_order_relaxed);
            snprintf(l, sizeof l, "[MGPU][U32] FGLock=2: trying %dx - the game's frame takes %.2f ms (%s), the step of %dx is %.2f ms.",
                     cur - 1, est / 1000.0, (rf > 0) ? "its Reflex report" : "between two presents; no Reflex report", cur - 1, (double)step_dn / 1000.0);
            mgpu::diag::info(l);
        }
        else
            next_trial = q + fq * 5;          // looked, not fast enough: look again in 5 s
    }
}

// ---- U40 (local build): FGLock's wait at the game's simulation start ----
// The tick below waited in finish_present. On a game that starts its next frame on another thread (Crimson Desert,
// Cyberpunk) that frame has then already read its input and stamped SIMULATION_START, and sits behind the wait: the
// driver's report showed "simulation start -> the game's present" grow by about one step (24 ms at the 26 ms step),
// all of it added to the latency on screen. With the hook of alt_ngx_hook.cpp (simwait) live and markers flowing, the
// SAME wait runs here instead, on the game's own thread, just before SIMULATION_START reaches the driver; the tick
// then only counts. No marker for a quarter of a second, the hook refused, or FGLockAt=0: the tick waits as before.
static int u26_ini_int(const char *key, int dflt, int lo, int hi);   // defined with the on-screen display, below
static int u40_pre_us();   // the game's report: simulation start -> its present call, microseconds (-1 = none); defined below
static int u40_rl_us();    // the game's report: render latency, microseconds (-1 = none); defined below
static std::atomic<int> g_u40_at{-1};                  // FGLockAt: -1 not read, 0 after the present (as before), 1 at the simulation start
static std::atomic<long long> g_u40_last_qpc{0};       // QPC of the last SIMULATION_START marker (0 = none yet)
static std::atomic<unsigned long long> g_u40_waited{0}, g_u40_late{0};
static std::atomic<bool> g_u40_busy{false};
// The output program's switch (2026-12-06): "in a menu, arrow keys and the wheel act as if held" - seen with the game
// held at its simulation start, gone with the game not held at all. Either place, at once; the file keeps it.
static void u40_set_at(int at)
{
    at = at != 0 ? 1 : 0;
    (void)mgpu::gpu1::ui_ini_write("FGLockAt", at);
    if (g_u40_at.load(std::memory_order_relaxed) < 0) return;   // not read yet: the first tick reads the file just written
    g_u40_at.store(at, std::memory_order_relaxed);
    mgpu::simwait::want(at == 1);
    char l[160];
    snprintf(l, sizeof l, "[MGPU][U40] FGLockAt=%d from the output program's panel: the game is now held %s.", at,
             at == 1 ? "at its simulation start" : "after its present");
    mgpu::diag::info(l);
}
static void u40_sim_wait()
{
    LARGE_INTEGER q{}, f{};
    QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
    g_u40_last_qpc.store(q.QuadPart, std::memory_order_relaxed);
    const int step_us = g_u23_step_us.load(std::memory_order_relaxed);   // published by the tick; 0 = not holding (menu, no in-between frames, lock off)
    const long long fq = f.QuadPart;
    if (step_us <= 0 || fq <= 0 || g_u40_at.load(std::memory_order_relaxed) != 1) return;
    if (g_u40_busy.exchange(true, std::memory_order_acquire)) return;    // a second thread stamping at the same moment: never two waits
    static long long next = 0;
    static HANDLE timer = nullptr;
    const long long step = fq * (long long)step_us / 1000000ll;
    if (next == 0 || q.QuadPart > next + step * 4 || q.QuadPart < next - step * 4) next = q.QuadPart - step;   // the first frame, or after a stall
    const long long target = next + step;
    if (q.QuadPart >= target)
    {
        g_u40_late.fetch_add(1ull, std::memory_order_relaxed);   // the game is slower than the step: never held
        next = q.QuadPart;
    }
    else
    {
        g_u40_waited.fetch_add(1ull, std::memory_order_relaxed);
        const long long coarse = target - fq / 1000;   // the timer to within 1 ms, the rest on the counter
        if (coarse > q.QuadPart)
        {
            if (timer == nullptr)
            {
                timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
                if (timer == nullptr) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
            LARGE_INTEGER due{};
            due.QuadPart = -((coarse - q.QuadPart) * 10000000ll / fq);
            if (timer != nullptr && due.QuadPart < 0 && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                (void)WaitForSingleObject(timer, 100);
        }
        for (;;)
        {
            QueryPerformanceCounter(&q);
            if (q.QuadPart >= target) break;
            YieldProcessor();
        }
        next = target;
    }
    g_u40_busy.store(false, std::memory_order_release);
}

static void mgpu_u23_lock_tick(reshade::api::swapchain *swapchain)
{
    static long long u32_exit = 0;             // U32: the counter when the previous tick returned
    static long long next = 0;
    static HANDLE timer = nullptr;
    static unsigned long long waited = 0ull, late = 0ull, frames = 0ull, freed = 0ull;
    static long long win_t0 = 0;
    const int u32_mode = u23_lock_get();
    if (u32_mode == 0) { g_u23_step_us.store(0, std::memory_order_relaxed); next = 0; u32_exit = 0; return; }
    if (!t119_is_game_d3d12(swapchain)) return;
    if (g_u40_at.load(std::memory_order_relaxed) < 0)
    {   // U40: read once, the first time the lock is in use
        const int at = u26_ini_int("FGLockAt", 1, 0, 1);
        g_u40_at.store(at, std::memory_order_relaxed);
        mgpu::simwait::set_wait(&u40_sim_wait);
        mgpu::simwait::want(at == 1);
    }
    if (mgpu::simwait::pending()) mgpu::simwait::try_install();   // one relaxed load once it is live or refused
    // MGPU Link: while frames go to the output program the game is held at LinkFps (frame generation happens there, so
    // this add-on's own generator - what the two reads below ask - is not armed). 0 with HostLink=0 or in a menu.
    const int link_us = mgpu::hostlink::lock_step_us();
    const int step_us = (link_us != 0) ? link_us
                      : ((mgpu::fg::on() && mgpu::fg::ui_get(12) != 0) ? u23_step_us(mgpu::fg::ui_get(10), mgpu::fg::ui_get(13)) : 0);
    if (step_us == 0 || (link_us == 0 && !mgpu::fg::generating_recently()))
    {   // no frame generation with VRR pacing, or a menu / loading screen: not held
        g_u23_step_us.store(0, std::memory_order_relaxed); next = 0; ++freed;
        if (u32_mode == 2) u32_auto(0, 0, 0, 0, true);
        u32_exit = 0;
        return;
    }
    g_u23_step_us.store(step_us, std::memory_order_relaxed);
    LARGE_INTEGER q{}, f{};
    QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
    const long long fq = f.QuadPart;
    if (fq <= 0) return;
    if (u32_mode == 2) u32_auto(q.QuadPart, fq, u32_exit, mgpu::fg::ui_get(13), false);   // U32: may change the multiplier for the NEXT present
    const long long step = fq * (long long)step_us / 1000000ll;
    if (next == 0 || q.QuadPart > next + step * 4 || q.QuadPart < next - step * 4) next = q.QuadPart - step;   // the first frame, or after a stall
    const long long target = next + step;
    // U40: a SIMULATION_START marker in the last quarter second = the wait is running there
    static bool u40_was = false;
    const long long u40_last = g_u40_last_qpc.load(std::memory_order_relaxed);
    const bool u40_sim = g_u40_at.load(std::memory_order_relaxed) == 1 && mgpu::simwait::live() && u40_last != 0 &&
                         q.QuadPart - u40_last < fq / 4;
    if (u40_sim != u40_was)
    {
        u40_was = u40_sim;
        mgpu::diag::info(u40_sim ? "[MGPU][U40] FGLock now waits at the game's simulation start (before the frame reads its input), not after its present."
                                 : "[MGPU][U40] no SIMULATION_START marker for a quarter second: FGLock waits after the game's present again.");
    }
    if (u40_sim)
    {
        waited += g_u40_waited.exchange(0ull, std::memory_order_relaxed);
        late += g_u40_late.exchange(0ull, std::memory_order_relaxed);
        next = 0;               // this side starts afresh if the wait ever comes back to it
    }
    else if (q.QuadPart >= target)
    {
        ++late;                 // the game is slower than the step: never held
        next = q.QuadPart;
    }
    else
    {
        ++waited;
        const long long coarse = target - fq / 1000;   // the timer to within 1 ms, the rest on the counter
        if (coarse > q.QuadPart)
        {
            if (timer == nullptr)
            {
                timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
                if (timer == nullptr) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
            LARGE_INTEGER due{};
            due.QuadPart = -((coarse - q.QuadPart) * 10000000ll / fq);
            if (timer != nullptr && due.QuadPart < 0 && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                (void)WaitForSingleObject(timer, 100);
        }
        for (;;)
        {
            QueryPerformanceCounter(&q);
            if (q.QuadPart >= target) break;
            YieldProcessor();
        }
        next = target;
    }
    u32_exit = q.QuadPart;
    if (win_t0 == 0) win_t0 = q.QuadPart;
    if (++frames >= 1200ull)
    {
        const double secs = (double)(q.QuadPart - win_t0) / (double)fq;
        char l[520];
        snprintf(l, sizeof l, "[MGPU][U23] FGLock=%d, last %llu held game presents: multiplier %dx, shortest spacing %.3f ms, step %.3f ms "
                 "(%.2f game frames per second, %.1f on the display) | presents per second in this window %.2f (menus included) | "
                 "waited for the step %llu | LATE for it (the game was slower; not held) %llu | presents not held meanwhile (menu, "
                 "loading, no in-between frames) %llu.",
                 u32_mode, frames, mgpu::fg::ui_get(10), (double)mgpu::fg::ui_get(13) / 1000.0, (double)step_us / 1000.0, 1000000.0 / (double)step_us,
                 (double)mgpu::fg::ui_get(10) * 1000000.0 / (double)step_us, (secs > 0.0) ? (double)(frames + freed) / secs : 0.0, waited, late, freed);
        mgpu::diag::info(l);
        {   // U40: where the wait is, and what the game's own report says the frame spends before its present
            const int u40_pre = u40_pre_us(), u40_rl = u40_rl_us();
            char l2[420];
            snprintf(l2, sizeof l2, "[MGPU][U40] FGLockAt=%d: the wait is %s | SIMULATION_START markers seen %llu | the game's report: "
                     "simulation start -> its present call %.1f ms, render latency %.1f ms (-1 = no report; needs the latency line on "
                     "the picture or FGLock=2).",
                     g_u40_at.load(std::memory_order_relaxed), u40_sim ? "at the game's simulation start" : "after the game's present",
                     mgpu::simwait::marks(), (u40_pre >= 0) ? (double)u40_pre / 1000.0 : -1.0,
                     (u40_rl >= 0) ? (double)u40_rl / 1000.0 : -1.0);
            mgpu::diag::info(l2);
        }
        frames = 0ull; waited = 0ull; late = 0ull; freed = 0ull; win_t0 = q.QuadPart;
    }
}

// ---- U26 (local build): the bridge's own on-screen display, and the game's Reflex latency report ----
// The frame counter seen while playing is drawn by ReShade's SECOND runtime (the bridge window's, ReShade2.ini), whose
// settings page cannot be opened: the Settings tab the user reaches belongs to the GAME's runtime (ReShade.ini), so
// "Show FPS" there changes nothing on the picture. This draws the figures itself, on the bridge picture, from the
// panel's switches (mgpu.ini: OsdFps, OsdGameFps, OsdFrameTime, OsdLatency, OsdCorner, OsdScale), live.
// Latency: the driver's own report for the game's device (NvAPI_D3D_GetLatency, read only, twice a second, on the
// game's present thread; the same call LatencyProbe=1 makes). The figure is simulation start -> the game card has
// finished rendering the frame, as OptiScaler's "whole frame" line shows it. It does NOT include the bridge's part
// (transfer, neural passes, frame generation, its present) nor the input device or the display.
struct u26_frame_report
{
    unsigned long long frame_id, input_sample_time, sim_start, sim_end, render_submit_start, render_submit_end,
                       present_start, present_end, driver_start, driver_end, os_render_queue_start, os_render_queue_end,
                       gpu_render_start, gpu_render_end;
    unsigned int gpu_active_render_time_us, gpu_frame_time_us;
    unsigned char rsvd[120];
};
struct u26_latency_params
{
    unsigned int version;
    u26_frame_report frames[64];
    unsigned char rsvd[32];
};
static_assert(sizeof(u26_frame_report) == 240, "NV frame report must be 240 bytes");
static_assert(sizeof(u26_latency_params) == 15400, "NV_LATENCY_RESULT_PARAMS_V1 must be 15400 bytes");
static std::atomic<int> g_u26_loaded{0};
static std::atomic<int> g_u26_fps{1}, g_u26_game{0}, g_u26_ft{0}, g_u26_lat{0}, g_u26_corner{0}, g_u26_scale10{20};
static std::atomic<unsigned long long> g_u26_n_out{0}, g_u26_n_game{0};
static std::atomic<void *> g_u26_dev{nullptr}, g_u26_chain{nullptr}, g_u26_rt_bridge{nullptr};
static std::atomic<int> g_u26_lat_us{-1};            // simulation start -> GPU finished, microseconds (-1 = none)
static std::atomic<int> g_u26_stage_us[6];           // simulation, render submit, present, driver, render queue, GPU render
static std::atomic<int> g_u26_pre_us{-1};            // U27: simulation start -> the game's present call, microseconds (-1 = none)
static std::atomic<int> g_u26_rl_us{-1};             // U35: render latency as NVIDIA's overlay counts it - the frame entering the render queue -> GPU finished (-1 = none)
static int u40_pre_us() { return g_u26_pre_us.load(std::memory_order_relaxed); }   // U40
static int u40_rl_us() { return g_u26_rl_us.load(std::memory_order_relaxed); }     // U40
static std::atomic<int> g_u26_lat_state{0};          // 0 not asked yet, 1 reports, 2 no nvapi64 / entry, 3 the call failed, 4 no report
// U32: the time one game frame takes, from the game's own Reflex report (the longer of GPU render and simulation;
// mean of the last reports, refreshed twice a second). 0 = the game sends no report. Render submit and present are
// left out: FGLock's wait is inside the present call, so both stretch with the lock (25.9 and 18.9 ms at a 26 ms step).
static int u32_reflex_frame_us()
{
    if (g_u26_lat_state.load(std::memory_order_relaxed) != 1) return 0;
    int m = g_u26_stage_us[5].load(std::memory_order_relaxed);
    const int a = g_u26_stage_us[0].load(std::memory_order_relaxed);
    if (a > m) m = a;
    return (m > 0) ? m : 0;
}
static int u26_ini_int(const char *key, int dflt, int lo, int hi)
{
    char w[16] = {};
    mgpu::gpu1::ui_ini_read_word(key, w, sizeof w);
    if (w[0] == 0) return dflt;
    const int v = atoi(w);
    return (v < lo || v > hi) ? dflt : v;
}
static void u26_load()
{
    if (g_u26_loaded.load(std::memory_order_relaxed) != 0) return;
    int expect = 0;
    if (!g_u26_loaded.compare_exchange_strong(expect, 2, std::memory_order_acq_rel)) return;
    g_u26_fps.store(u26_ini_int("OsdFps", 1, 0, 1), std::memory_order_relaxed);
    g_u26_game.store(u26_ini_int("OsdGameFps", 0, 0, 1), std::memory_order_relaxed);
    g_u26_ft.store(u26_ini_int("OsdFrameTime", 0, 0, 1), std::memory_order_relaxed);
    g_u26_lat.store(u26_ini_int("OsdLatency", 0, 0, 1), std::memory_order_relaxed);
    g_u26_corner.store(u26_ini_int("OsdCorner", 0, 0, 3), std::memory_order_relaxed);
    g_u26_scale10.store(u26_ini_int("OsdScale", 20, 3, 60), std::memory_order_relaxed);   // U37: down to x0.3 (was x1.0)
    g_u26_loaded.store(1, std::memory_order_release);
}
static void u26_set(const char *key, std::atomic<int> &a, int v)
{
    a.store(v, std::memory_order_relaxed);
    char w[16];
    snprintf(w, sizeof w, "%d", v);
    (void)mgpu::gpu1::ui_ini_write_word(key, w);
}
// U27: simulation start -> the bridge's present of that real frame, microseconds; -1 when a part is missing.
// = (simulation start -> the game's present call, from the driver's report) + (the game recording the frame at that
// present -> the bridge presenting it, on the bridge's own clock: the game card's render, the transfer, the neural
// passes, frame generation and its pacing). The two parts meet at the game's present, so nothing is counted twice.
static int u27_total_us()
{
    const int pre = g_u26_pre_us.load(std::memory_order_relaxed);
    const int b = mgpu::fg::on() ? mgpu::fg::ui_get(14) : -1;
    return (pre >= 0 && b >= 0) ? pre + b : -1;
}
static void u26_note_game(void *dev, void *chain)
{
    g_u26_chain.store(nullptr, std::memory_order_release);   // never a new chain with the old device
    g_u26_dev.store(dev, std::memory_order_release);
    g_u26_chain.store(chain, std::memory_order_release);
}
static void u26_chain_destroyed(void *chain)
{
    void *expect = chain;
    (void)g_u26_chain.compare_exchange_strong(expect, nullptr, std::memory_order_acq_rel);
}
// The game's present thread, on the game's chain. Nothing unless the latency line is switched on.
static void u26_on_present(void *chain)
{
    if (g_u26_lat.load(std::memory_order_relaxed) == 0 && u23_lock_get() != 2) return;   // U32: FGLock=2 reads the report too
    if (chain == nullptr || chain != g_u26_chain.load(std::memory_order_acquire)) return;
    static long long last = 0;
    static long long nv_retry = 0;
    LARGE_INTEGER q{}, f{};
    QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
    if (f.QuadPart <= 0 || (last != 0 && q.QuadPart - last < f.QuadPart / 2)) return;
    last = q.QuadPart;
    typedef void *(__cdecl *pf_qi)(unsigned int);
    typedef int (__cdecl *pf_lat)(IUnknown *, void *);
    static pf_lat get = nullptr;
    static bool final_no = false;
    if (get == nullptr && !final_no && (nv_retry == 0 || q.QuadPart - nv_retry > f.QuadPart * 3))
    {
        nv_retry = q.QuadPart;
        const HMODULE nv = GetModuleHandleW(L"nvapi64.dll");   // never loaded by us
        if (nv != nullptr)
        {
            const pf_qi qi = (pf_qi)(void *)GetProcAddress(nv, "nvapi_QueryInterface");
            if (qi != nullptr) get = (pf_lat)qi(0x1A587F9Cu);   // NvAPI_D3D_GetLatency
            if (get == nullptr)
            {
                final_no = true;
                mgpu::diag::info("[MGPU][U26] latency: nvapi64.dll has no NvAPI_D3D_GetLatency entry - no figure.");
            }
            else
                mgpu::diag::info("[MGPU][U26] latency: NvAPI_D3D_GetLatency resolved; the game's own report is read twice a second (read only).");
        }
    }
    if (get == nullptr) { g_u26_lat_state.store(2, std::memory_order_relaxed); g_u26_lat_us.store(-1, std::memory_order_relaxed); return; }
    void *dev = g_u26_dev.load(std::memory_order_acquire);
    if (dev == nullptr) return;
    static u26_latency_params *buf = nullptr;
    if (buf == nullptr) buf = (u26_latency_params *)malloc(sizeof(u26_latency_params));
    if (buf == nullptr) return;
    memset(buf, 0, sizeof(u26_latency_params));
    buf->version = (unsigned)sizeof(u26_latency_params) | (1u << 16);
    const int r = get(reinterpret_cast<IUnknown *>(dev), buf);
    static bool said = false;
    if (r != 0)
    {
        g_u26_lat_state.store(3, std::memory_order_relaxed); g_u26_lat_us.store(-1, std::memory_order_relaxed);
        if (!said) { said = true; char l[160]; snprintf(l, sizeof l, "[MGPU][U26] latency: NvAPI_D3D_GetLatency returned %d (said once).", r); mgpu::diag::info(l); }
        return;
    }
    // the newest reports sit at the end; the mean of the valid ones among the last 16
    unsigned long long sum = 0, st[6] = {}, pre = 0, rl = 0;
    unsigned n = 0, n_pre = 0, n_rl = 0;
    for (int i = 63; i >= 48; --i)
    {
        const u26_frame_report &fr = buf->frames[i];
        if (fr.frame_id == 0ull || fr.sim_start == 0ull || fr.gpu_render_end <= fr.sim_start) continue;
        const unsigned long long whole = fr.gpu_render_end - fr.sim_start;
        if (whole > 2000000ull) continue;
        auto span = [](unsigned long long a, unsigned long long b) -> unsigned long long { return (a != 0ull && b > a && b - a < 2000000ull) ? b - a : 0ull; };
        sum += whole;
        st[0] += span(fr.sim_start, fr.sim_end);
        st[1] += span(fr.render_submit_start, fr.render_submit_end);
        st[2] += span(fr.present_start, fr.present_end);
        st[3] += span(fr.driver_start, fr.driver_end);
        st[4] += span(fr.os_render_queue_start, fr.os_render_queue_end);
        st[5] += span(fr.gpu_render_start, fr.gpu_render_end);
        if (const unsigned long long p = span(fr.sim_start, fr.present_start)) { pre += p; ++n_pre; }   // U27
        // U35: the queue's start when the report carries one, else the GPU's own start
        if (const unsigned long long r = span(fr.os_render_queue_start != 0ull ? fr.os_render_queue_start : fr.gpu_render_start, fr.gpu_render_end)) { rl += r; ++n_rl; }
        ++n;
    }
    if (n == 0u)
    {
        g_u26_lat_state.store(4, std::memory_order_relaxed); g_u26_lat_us.store(-1, std::memory_order_relaxed); g_u26_pre_us.store(-1, std::memory_order_relaxed);
        g_u26_rl_us.store(-1, std::memory_order_relaxed);   // U35
        mgpu::hostlink::note_latency(-1, -1);   // MGPU Link
        if (!said) { said = true; mgpu::diag::info("[MGPU][U26] latency: the driver has no frame report for the game's device yet (the game sends none, or Reflex is off). Said once."); }
        return;
    }
    for (int k = 0; k < 6; ++k) g_u26_stage_us[k].store((int)(st[k] / n), std::memory_order_relaxed);
    g_u26_pre_us.store(n_pre != 0u ? (int)(pre / n_pre) : -1, std::memory_order_relaxed);
    g_u26_rl_us.store(n_rl != 0u ? (int)(rl / n_rl) : -1, std::memory_order_relaxed);   // U35
    // MGPU Link: the same two figures go to the output program, which draws the on-screen display on its picture
    mgpu::hostlink::note_latency(n_rl != 0u ? (int)(rl / n_rl) : -1, n_pre != 0u ? (int)(pre / n_pre) : -1);
    g_u26_lat_us.store((int)(sum / n), std::memory_order_relaxed);
    if (g_u26_lat_state.exchange(1, std::memory_order_relaxed) != 1)
    {
        char l[260];
        snprintf(l, sizeof l, "[MGPU][U26] latency: reports arriving - simulation start to GPU finished %.1f ms over %u frame(s) "
                 "(simulation %.1f, render submit %.1f, present %.1f, driver %.1f, render queue %.1f, GPU render %.1f).",
                 (double)(sum / n) / 1000.0, n, (double)(st[0] / n) / 1000.0, (double)(st[1] / n) / 1000.0, (double)(st[2] / n) / 1000.0,
                 (double)(st[3] / n) / 1000.0, (double)(st[4] / n) / 1000.0, (double)(st[5] / n) / 1000.0);
        mgpu::diag::info(l);
    }
}

#if defined(MGPU_HAVE_IMGUI)
// The panel. Drawn into the BRIDGE runtime's overlay - press Home over the
// bridge window to open it.
//
// Everything it touches goes through the plain-scalar accessors in
// gpu1_context.hpp, so this stays the only file that knows about both ReShade
// and the stream.
//
// Deliberately read-then-write, never read-modify-write across a frame: the
// callback runs on the presenting thread, the stream runs on the bridge thread,
// and holding a value across the gap is how a slider fights with a hotkey.
// ---- R153: IS THE GAME AT DLAA? ASK IT, DO NOT TELL THE USER TO ----
//
// The panel used to be able to say only what the two upscaling modes ARE. It
// could not say which one this title needs, so the honest options were a
// static line of advice under the radios - "use Experimental if you have DLAA"
// - or silence. Advice is the wrong instrument here for the same reason the
// old [C2-SR] refusal was: it states a rule and leaves the user to apply it to
// a fact only the add-on can see, and a rule that cannot be checked against
// the run is a rule nobody reports as wrong.
//
// The game declares the fact on every EvaluateFeature.
// DLSS.Render.Subrect.Dimensions against DLSS.Width/Height is render extent
// against display extent, the calibrator captures both (KEY_RENDER_EXT and
// KEY_DISPLAY_EXT), and R152 already decides whether R is inheritable from
// exactly this comparison. So the panel reads the same fact from the same
// table and CANNOT disagree with the refusal - one fact, two readers.
//
// THREE ANSWERS, AND THE THIRD IS NOT A GUESS:
//    1  render == display. The game is at native or DLAA, Native Upscaling has
//       nothing to inherit, and R152 will refuse it. Say so.
//    0  render <  display. The game is upscaling; Native Upscaling is correct
//       and the panel stays quiet. Silence is the right output here - a line
//       that does not apply is what trains people past the coloured text.
//   -1  NO ANSWER. Calib=0, or nothing captured yet because the game has not
//       evaluated DLSS. Also the case on a title with no DLSS at all. The
//       panel says nothing: reporting "not DLAA" from an absent table is the
//       empty-list-recorded-as-a-fact mistake, and it would contradict the
//       refusal on a Calib=0 run where the buffer extent is all R152 has.
//
// Called only while the panel is drawn, so the read costs nothing on the
// present path. Live rather than latched on purpose: a preset change mid-run
// moves render_w within a frame, and the header two boxes down already tracks
// state that way.
// R171. The game's own DLSS mode, by the NGX PerfQuality value the calibrator
// already captures. Named here because a person can check "Quality" against
// their own game menu and cannot check "perf_quality=2" against anything.
static const char *mgpu_dlss_mode_name(int q)
{
    switch (q)
    {
    case 0: return "Max Perf";
    case 1: return "Balanced";
    case 2: return "Quality";
    case 3: return "Ultra Perf";
    case 4: return "Ultra Quality";
    case 5: return "DLAA";
    default: return nullptr;
    }
}

static int mgpu_game_is_native(int *out_quality = nullptr)
{
    if (out_quality != nullptr) *out_quality = -1;
    mgpu::calibrator::table t{};
    if (!mgpu::calibrator::read(t)) return -1;
    if (out_quality != nullptr && (t.have & mgpu::calibrator::KEY_QUALITY) != 0u)
        *out_quality = (int)t.perf_quality;
    if ((t.have & mgpu::calibrator::KEY_RENDER_EXT)  == 0u) return -1;
    if ((t.have & mgpu::calibrator::KEY_DISPLAY_EXT) == 0u) return -1;
    if (t.render_w == 0u || t.render_h == 0u ||
        t.display_w == 0u || t.display_h == 0u) return -1;

    // The same STRICTLY-SMALLER test R152 uses to decide inheritability, so
    // the two can never answer differently on the same table.
    return (t.render_w < t.display_w && t.render_h < t.display_h) ? 0 : 1;
}

// MGPU Link (2026-12-01): the game side's tab. The settings live in the output program's panel (Home, once the picture
// is up); the bridge's long panel below is no longer registered and goes when its code does.
static void draw_link_note(reshade::api::effect_runtime *)
{
    ImGui::TextUnformatted("MGPU Link");
    // THE OUTPUT PROGRAM, STARTED AGAIN (2026-12-08): why it stopped, and what happens next
    const mgpu::hostlink::lost_info li = mgpu::hostlink::lost();
    char why[200] = "";
    switch (li.why)
    {
    case 1: snprintf(why, sizeof why, "출력 프로그램이 종료됨 (코드 %u)", li.code); break;
    case 2: snprintf(why, sizeof why, "출력 프로그램이 오류를 보고하고 종료됨"); break;
    case 3: snprintf(why, sizeof why, "출력 프로그램이 30초 동안 화면을 내보내지 못해 강제 종료함"); break;
    case 4: snprintf(why, sizeof why, "출력 카드의 그래픽 드라이버가 재시작됨 (0x%08X)", li.code); break;
    case 5: snprintf(why, sizeof why, "연결에 필요한 것을 다시 만들지 못함"); break;
    default: break;
    }
    if (mgpu::hostlink::owns_picture())
    {
        ImGui::TextDisabled("출력 프로그램이 화면을 표시하고 있습니다. 설정은 그쪽 패널(Home)에 있습니다.");
        if (li.restarts > 0 && why[0] != 0)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "출력 프로그램을 %d번 다시 시작했습니다. 마지막 이유: %s. "
                               "그때의 기록은 mgpu_host\\mgpu_host_prev.log에 있습니다.", li.restarts, why);
    }
    else if (mgpu::hostlink::on())
    {
        if (li.retry_ms >= 0 && why[0] != 0)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s. %.0f초 뒤 다시 시작합니다 (%d / 5).", why, li.retry_ms / 1000.0 + 0.5, li.restarts);
        else
            ImGui::TextDisabled("DLSS가 켜진 게임의 첫 프레임을 기다리는 중입니다. 그 뒤 Home 키로 출력 쪽 패널을 열 수 있습니다.");
    }
    else if (li.final && why[0] != 0)
    {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s.", why);
        if (li.why == 4)
            ImGui::TextWrapped("출력 카드가 감당하지 못했을 수 있습니다(과부하). 게임을 다시 실행해야 하며, 게임 프레임이나 배수를 낮춰 보세요.");
        else
            ImGui::TextWrapped("다시 시작하지 않습니다(%s). 게임을 다시 실행하세요.",
                               li.why == 5 ? "연결을 다시 만들 수 없음" : li.restarts >= 5 ? "이미 5번 다시 시작함" : "시작하자마자 두 번 연속 멈춤");
        ImGui::TextDisabled("기록: mgpu_host\\mgpu_host_prev.log, 게임 폴더의 ReShade.log");
    }
    else
        ImGui::TextDisabled("출력 프로그램이 실행되고 있지 않습니다. 아직 시작 전이거나(게임의 첫 프레임과 함께 시작됩니다) 멈춘 상태입니다. "
                            "mgpu_host\\mgpu_host.log를 확인하세요. (mgpu.ini의 HostLink=0은 연결 기능을 완전히 끕니다.)");
}

static void draw_mgpu_overlay(reshade::api::effect_runtime *)
{
    // P7.10: THE UNSUPPORTED-API MESSAGE HAS TO LIVE HERE, and it is worth
    // saying why, because the obvious place was the bridge window's title and
    // that place cannot work. On a D3D11 or Vulkan title no D3D12 render device
    // is ever found, so no adapter is selected, so no device is created, so no
    // window exists to carry a title. This panel is registered on the GAME's
    // runtime as well, and ReShade's overlay draws on D3D11 and Vulkan - so it
    // is the one surface that still exists when the add-on has nothing to do.
    // A user who installs this on a D3D11 game and sees nothing at all has been
    // given no way to find out why, and will reasonably conclude it is broken.
    {
        mgpu::adapter::selection_result sel;
        mgpu::adapter::get_selection(sel);
        if (!sel.valid && mgpu::adapter::non_d3d12_swapchain_events() != 0)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                               "D3D11 and Vulkan are not supported. This add-on does nothing here.");
            ImGui::TextDisabled("It hooks ReShade's D3D12 path. Some Unity titles accept -force-d3d12.");
            return;
        }
    }

    // V19. Tell the bridge the panel is open, so AutoArm waits. Settings are
    // read at arm time, so a menu that gets armed out from under the reader is
    // a menu that does nothing.
    mgpu::gpu1::ui_panel_drawn();

    {   // MGPU Link: who does DLSS 5. Above both forms of the panel. Live; written to mgpu.ini (OwnDlss5).
        ImGui::SeparatorText("MGPU Link");
        bool own = mgpu::hostlink::own_dlss5();
        if (ImGui::Checkbox("DLSS 5 by this add-on", &own))
        {
            mgpu::hostlink::set_own_dlss5(own);
            (void)mgpu::gpu1::ui_ini_write("OwnDlss5", own ? 1 : 0);
        }
        if (own) ImGui::TextDisabled("Off: the frame goes on as the game made it, and an add-on of the output side (RenoDX DLSS) does DLSS 5.");
        else     ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "Off: DLSS 5 is left to an add-on of the output side. The settings below do nothing meanwhile.");
        ImGui::TextDisabled("While the output program shows the frames, Home opens ITS panel (MGPU Link, MFG Unlock, RenoDX DLSS).");
        ImGui::TextDisabled("This older panel is then on Ctrl+Home.");
    }

    // The simple mode REPLACES the panel instead of greying parts of it out. `Advanced >>` at
    // its bottom, the checkbox in the editor section, and CTRL+ALT+F4 all switch back. Every
    // control it draws calls the same setter the full panel does - same state, less on screen.
    if (mgpu::psimple::enabled())
    {
        mgpu::psimple::draw_simple_panel();
        return;
    }


    mgpu::gpu1::ui_state st;
    mgpu::gpu1::ui_read(st);

    if (mgpu::t119::panel_stats())   // T1.17 (PanelStats=1): measured from game-swapchain present events
    {
        ImGui::SeparatorText("GAME PRESENT (live)");
        if (g_t117_present_samples.load(std::memory_order_relaxed))
            ImGui::Text("%.1f FPS | %.2f ms/present", g_t117_present_fps.load(std::memory_order_relaxed), g_t117_present_ms.load(std::memory_order_relaxed));
        else
            ImGui::TextDisabled("Waiting for game presents (about 1 second)...");
        ImGui::TextDisabled("CPU present cadence; not GPU execution time or input latency.");
    }

    // One status line, not three. It changes rather than accumulating.
    if (!st.armed)
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                           "Not armed - CTRL+ALT+F10 in gameplay. Settings below apply on arm.");
    else if (st.summarised)
        ImGui::TextUnformatted("Finished - ran to its bound. Restart the game to run another.");

    // ========================= BOX 1: THE BRIDGE =========================
    //
    // Split into two boxes in V11 because the panel had become one column of
    // unrelated things. This box is the NEURAL side - what the bridge does with
    // the frame and how fast it is doing it. The DLSS box below is the
    // UPSCALER's state, which is a different feature with a different handle
    // and, unlike everything here, cannot be changed while armed.
// ---- V12: TWO COLUMNS, NOT ONE TALL STACK ----
    //
    // The single column had grown past a screen, so the DLSS box was below the
    // fold and you had to scroll to find it. Two children side by side, each
    // scrolling on its own, puts both in view at once.
    //
    // IT FALLS BACK TO STACKED BELOW 640 px. A two-column layout in a narrow
    // overlay is two unreadable columns, which is worse than scrolling. The
    // overlay's width is the user's to change and we do not control it.
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const bool  two_col = (avail_w >= 640.0f);
    const float col_w   = two_col
        ? (avail_w - ImGui::GetStyle().ItemSpacing.x) * 0.5f
        : avail_w;
    // [OURS] 2026-10-12: THE OPERATOR'S POINT, AND IT WAS RIGHT. 560 was a guess, and it
    // was the whole bug: the two boxes stopped there and everything below - inside a window
    // that already reaches the display's height - was dead space, while the left box's own
    // content ran past 560 and needed the panel scrollbar (that is exactly how the Neural
    // scale controls got "hidden", and why the log box that briefly filled this space was
    // the only thing visible in it). Take the region that is actually available, minus the
    // room the Probe section and the warning lines need underneath the boxes.
    float col_h   = st.nrs_on ? (ImGui::GetContentRegionAvail().y - 130.0f) : 560.0f;   // R299: main's 560 unless NRScale is set
    // T1.19 UI4K1 (Dom; PanelAutoHeight=1 only, and not when R299 already sized it): the two boxes take the
    // height ReShade gives the add-on, keeping 170 px for the section below, with 560 px as the floor. It
    // does not resize ReShade's own window. Key absent: main's 560.
    // U21 (local build): always, key or not - 560 px left most of a tall overlay empty. And the room kept for the
    // section below is counted in rows of the font in use, not 170 px: at a large font that section (Probe, Simple
    // panel, the two notes, install layout, where to send a log) is about 315 px, so 170 pushed its last lines
    // off the bottom. 4 rows with a frame, 5 text rows, separators. More lines there (probe on, install problem)
    // scroll the tab, as before.
    if (!st.nrs_on)
    {
        const float avail_h = ImGui::GetContentRegionAvail().y;
        const float reserve_below = 4.0f * ImGui::GetFrameHeightWithSpacing() + 5.0f * ImGui::GetTextLineHeightWithSpacing() +
                                    4.0f * ImGui::GetStyle().ItemSpacing.y;
        if (avail_h > 560.0f + reserve_below) col_h = avail_h - reserve_below;
    }

    ImGui::BeginChild("mgpu_box_bridge", ImVec2(col_w, col_h), true);
    ImGui::SeparatorText("MGPU BRIDGE  -  neural rendering");

    // [OURS] 2026-10-12. The two columns are the BOX pair above (mgpu_box_bridge and
    // mgpu_box_dlss), each sized to the region that is actually available. An earlier attempt
    // of mine used ImGui::Columns() here instead; it was removed because columns lay out at
    // their CONTENT's height, so they can never claim the space below - which is the whole
    // thing the operator was pointing at.
    // PANEL SCALE, and the honest reason for it.
    //
    // The operator's actual complaint, in their words: the left column hides the Neural
    // scale controls below the fold and the panel's own scrollbar has to be dragged to
    // reach them - "make both columns taller so they use the black area below, then I do
    // not need the wheel". The black area is not unused column space: ReShade's overlay
    // window is already at the display's height, so there is nothing below to grow into.
    // The only way to show everything at once is to make the content SHORTER - so the whole
    // tab is scaled down (io.FontGlobalScale). PanelScale=0.85 by default; 0.75 fits more,
    // 1.00 is ReShade's own size.
    {
        static float panel_scale = -1.0f;
        if (panel_scale < 0.0f)
        {
            float v = 0.85f;
            // read once per session; the panel is not the place to re-read a file every frame
            wchar_t ini[MAX_PATH] = {};
            HMODULE self = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&draw_mgpu_overlay, &self);
            char mod[MAX_PATH] = {};
            if (self != nullptr && GetModuleFileNameA(self, mod, MAX_PATH) > 0)
            {
                char *slash = strrchr(mod, '\\');
                if (slash != nullptr)
                {
                    *slash = 0;
                    char path[MAX_PATH] = {};
                    snprintf(path, sizeof path, "%s\\mgpu.ini", mod);
                    FILE *f = fopen(path, "rb");
                    if (f != nullptr)
                    {
                        char buf[65536];
                        const size_t got = fread(buf, 1, sizeof buf - 1, f);
                        buf[got] = 0;
                        fclose(f);
                        const char *k = strstr(buf, "PanelScale=");
                        if (k != nullptr) { const float pv = (float)atof(k + 11); if (pv > 0.5f && pv <= 1.5f) v = pv; }
                    }
                }
            }
            panel_scale = v;
        }
        if (st.nrs_on) ImGui::GetIO().FontGlobalScale = panel_scale;   // R299: ReShade's font scale is untouched unless NRScale is set
    }
    {
    // ---- Model tuning, first and always visible ----
    //
    // Moved to the top in P7.10. These are the controls the reference
    // implementation sets and this one leaves at the feature's defaults, so
    // they are the first thing to reach for when the image looks wrong - and
    // "the image looks wrong" is why most people will open this panel at all.
    // Burying them under four other groups meant nobody found them.
    ImGui::SeparatorText("Model");

    int style_i = (int)(st.style + 0.5f);
    ImGui::TextUnformatted("Style");
    ImGui::SameLine();
    if (ImGui::RadioButton("A", &style_i, 0)) mgpu::gpu1::ui_set_tuning_value(3, 0.0f);
    ImGui::SameLine();
    if (ImGui::RadioButton("B", &style_i, 1)) mgpu::gpu1::ui_set_tuning_value(3, 1.0f);
    ImGui::SameLine();
    if (ImGui::RadioButton("C", &style_i, 2)) mgpu::gpu1::ui_set_tuning_value(3, 2.0f);

    float tone = st.tone_strength;
    if (ImGui::SliderFloat("tone", &tone, 0.0f, 2.0f, "%.2f"))
        mgpu::gpu1::ui_set_tuning_value(0, tone);
    float structure = st.structure_strength;
    if (ImGui::SliderFloat("structure", &structure, 0.0f, 2.0f, "%.2f"))
        mgpu::gpu1::ui_set_tuning_value(1, structure);
    if (st.structure_in_use < st.structure_strength)   // R406
        ImGui::TextDisabled("structure is held at %.2f: the final pass is on Light-FP8, which strobes above it", st.structure_in_use);
    float skin = st.skin_strength;
    if (ImGui::SliderFloat("skin", &skin, 0.0f, 2.0f, "%.2f"))
        mgpu::gpu1::ui_set_tuning_value(2, skin);
    bool mask = st.auto_mask;
    if (ImGui::Checkbox("auto mask", &mask))
        mgpu::gpu1::ui_set_tuning_value(4, mask ? 1.0f : 0.0f);

    if (!st.tuning_on)
        ImGui::TextDisabled("Not applied yet - move any control above to enable the group.");
    else
    {
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Applied - this is a tuning run.");
        ImGui::SameLine();
        if (ImGui::SmallButton("reset")) mgpu::gpu1::ui_set_tuning(false);
    }
    ImGui::TextDisabled("Washed or flat colour? Take tone down - 0.00 fixed it on the dev rig.");

    // ---- Passes ----
    ImGui::SeparatorText("Passes");
    int passes = (int)st.passes;
    for (unsigned i = 1; i <= st.max_passes; ++i)
    {
        char lab[8];
        snprintf(lab, sizeof lab, "x%u", i);
        if (i > 1) ImGui::SameLine();
        if (ImGui::RadioButton(lab, &passes, (int)i))
            mgpu::gpu1::ui_set_passes(i);
    }
    // ONE line, and it goes red when the setting it warns about is active. The
    // panel used to carry six lines of explanation here; a warning nobody
    // finishes reading is not a warning. The reasoning is in mgpu.ini.
    // R319a: with the residual 2nd pass armed (Light / Medium) the second pass is
    // lighter, so the line says what is true for it; Full keeps the original line.
    if (passes >= 2 && mgpu::residual::carries(1u))   // R332: pass 2 itself, not "any pass" (NRS=1 + Pass2=full)
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                           "x2 adds a lighter second pass on the second GPU. "
                           "It uses more power than x1.");
    else if (passes >= 2)
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                           "x2 is free to the game but holds the second GPU near its power "
                           "limit. x1 recommended.");
    else
        ImGui::TextDisabled("x1 leaves the second GPU about half idle.");

    // ---- R352 / R355 (0.5.0, Marcelo): the pass settings and what is running, at the top level ----
    // Marcelo's shape (23:43): per pass, "Network" with two buttons - Light-FP8 (the small network,
    // NRPreset<i>=0) in GREEN with "FPS+" under it, Full-FP8 (the big network, NRPreset<i>=1) in RED with
    // "FPS-" under it; below, "Resolution" with two buttons - Residual Neural (our residual on that pass)
    // GREEN / FPS+, Native (a full pass) RED / FPS-. The selected button is drawn solid, the other dimmed.
    // Under the header (R411, 0.6.0): three preset buttons - Best Quality-Performance (the 0.6.0 default), Best
    // Performance, Path Tracing - see the block itself. (Before R411: one button, the R360 default.)
    // Keys (all read at arm; the file is written, the restart line shows while it differs from what loaded):
    //   network: NRPreset<i> 0 | 1 (R349)
    //   pass 1 resolution: NRS 1 | 0 (R332)
    //   pass 2 resolution: with NRS=1 -> Pass2 nrs | full; with NRS=0 -> ResidualPass 2 | 0 (the 0.4.0 keys,
    //            Medium / Full), so pass 2 can be Residual whatever pass 1 is
    //   pass 3 / 4 resolution: Pass3 / Pass4 nrs | full (R350; the module reads them with NRS=1 only, so
    //            they are enabled while pass 1 is Residual)
    //   frame generation on the neural card: FrameGen 4 | 0 (R341)
    {
        static bool pm_loaded = false;
        static int  pm_net_file[4] = {}, pm_net_want[4] = {};   // 0 Light-FP8 (small), 1 Full-FP8 (big)
        static int  pm_res_file[4] = {}, pm_res_want[4] = {};   // 1 Residual Neural, 0 Native
        static int  pm_fg_file = 0, pm_fg_want = 0;              // R411: FrameGen 0 / 3 (FSR) / 4 (DLSS)
        static int  pm_dyn_file = 0;                             // R411: FGDisplayCheck in the file (shown while not armed)
        static int  pm_mul_want = 2;                             // U20: FGMulti as the file has it (2..4)
        static int  pm_vs_file = 0, pm_vs_want = 0;              // R412: PresentVsync (read at arm: a restart applies it)
        static int  pm_best_want = 0;                            // R414: BestQuality (the mode), as the file / bridge has it
        static int  pm_x2_file = 0, pm_x2_want = 0;              // R361: pass 1's network at x2+ (NRPreset1x2; absent = NRPreset1)
        // Literals, not stack buffers: ui_ini_read / ui_ini_write keep the key POINTER in their mirror.
        static const char *const pm_net_key[4]  = { "NRPreset1", "NRPreset2", "NRPreset3", "NRPreset4" };
        static const char *const pm_pass_key[4] = { "NRS", "Pass2", "Pass3", "Pass4" };
        auto load_file = [&]()
        {
            const int fb = mgpu::gpu1::ui_ini_read("NRPreset", 0);
            const bool nrs1 = (mgpu::gpu1::ui_ini_read("NRS", 0) == 1);
            const int rp = mgpu::gpu1::ui_ini_read("ResidualPass", 0);
            for (unsigned i = 0; i < 4u; ++i)
            {
                const int v = mgpu::gpu1::ui_ini_read(pm_net_key[i], fb);
                pm_net_file[i] = (v == 1) ? 1 : 0;   // 2 (small, explicit) shows as Light-FP8
                if (i == 0u) pm_res_file[i] = nrs1 ? 1 : 0;
                else
                {
                    char w[16] = {};
                    mgpu::gpu1::ui_ini_read_word(pm_pass_key[i], w, sizeof w);
                    if (i == 1u)
                        pm_res_file[i] = nrs1 ? ((w[0] != 0) ? ((w[0] == 'n' || w[0] == 'N') ? 1 : 0) : (rp == 2 ? 1 : 0))
                                              : (rp == 2 ? 1 : 0);
                    else
                        pm_res_file[i] = (nrs1 && (w[0] == 'n' || w[0] == 'N')) ? 1 : 0;
                }
                pm_net_want[i] = pm_net_file[i];
                pm_res_want[i] = pm_res_file[i];
            }
            {
                const int fgv = mgpu::gpu1::ui_ini_read("FrameGen", 0);
                pm_fg_file = (fgv == 4 || fgv == 3) ? fgv : 0;
            }
            pm_fg_want = pm_fg_file;
            {
                char w[16] = {};
                mgpu::gpu1::ui_ini_read_word("FGDisplayCheck", w, sizeof w);   // R411: the file, not the 12-slot mirror
                pm_dyn_file = (w[0] == '1') ? 1 : 0;
            }
            {
                char w[16] = {};
                mgpu::gpu1::ui_ini_read_word("FGMulti", w, sizeof w);   // U20: no line = 2
                pm_mul_want = (w[0] >= '2' && w[0] <= '4' && w[1] == 0) ? (w[0] - '0') : 2;
            }
            {
                char w[16] = {};
                mgpu::gpu1::ui_ini_read_word("PresentVsync", w, sizeof w);   // R412: no line = 1 (the arm's default)
                pm_vs_file = (w[0] == '0') ? 0 : 1;
                pm_vs_want = pm_vs_file;
            }
            {
                char w[16] = {};
                mgpu::gpu1::ui_ini_read_word("BestQuality", w, sizeof w);   // R414: no line = off
                pm_best_want = (w[0] == '1') ? 1 : 0;
            }
            {
                char w[16] = {};
                mgpu::gpu1::ui_ini_read_word("NRPreset1x2", w, sizeof w);   // R361
                pm_x2_file = (w[0] == 0) ? pm_net_file[0] : ((atoi(w) == 1) ? 1 : 0);
                pm_x2_want = pm_x2_file;
            }
        };
        if (!pm_loaded) { pm_loaded = true; load_file(); }
        // write one pass's resolution choice; returns whether the file took it
        auto write_res = [&](unsigned i, int res) -> bool
        {
            if (i == 0u) return mgpu::gpu1::ui_ini_write("NRS", res);
            if (i == 1u)
            {
                if (pm_res_want[0] == 1) return mgpu::gpu1::ui_ini_write_word("Pass2", res ? "nrs" : "full");
                return mgpu::gpu1::ui_ini_write("ResidualPass", res ? 2 : 0);
            }
            return mgpu::gpu1::ui_ini_write_word(pm_pass_key[i], res ? "nrs" : "full");
        };
        // R414: any manual network / resolution change, Best Performance or Path Tracing turns the mode off
        auto r414_best_off = [&]()
        {
            if (pm_best_want == 0) return;
            if (mgpu::gpu1::ui_ini_write_word("BestQuality", "0")) pm_best_want = 0;
            mgpu::gpu1::ui_set_best(false);
        };
        // one choice button: solid in its colour when selected, dimmed when not
        auto pick = [&](const char *label, bool selected, bool green, float w) -> bool
        {
            const ImVec4 on  = green ? ImVec4(0.18f, 0.62f, 0.30f, 1.0f) : ImVec4(0.72f, 0.24f, 0.24f, 1.0f);
            const ImVec4 off = green ? ImVec4(0.18f, 0.62f, 0.30f, 0.28f) : ImVec4(0.72f, 0.24f, 0.24f, 0.28f);
            ImGui::PushStyleColor(ImGuiCol_Button, selected ? on : off);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, on);
            const bool clicked = ImGui::Button(label, ImVec2(w, 0.0f));
            ImGui::PopStyleColor(3);
            return clicked;
        };
        const float bw = 150.0f, x0 = 110.0f, gap = 8.0f;

        ImGui::SeparatorText("Pass settings");
        bool differs = false;
        const unsigned np = (st.max_passes < 4u) ? st.max_passes : 4u;
        // R411 (0.6.0, Marcelo 2026-11-15): three preset buttons. Each writes every pass's network and resolution to the
        // file (the ini first, R364) and, armed, applies them live. Frame generation is its own switch (R405).
        //   Best Quality-Performance (the 0.6.0 default, Marcelo 21:14): pass 1 Light-FP8 on Native (x1 and x2+),
        //     the last pass Full-FP8 Residual, passes between Light-FP8 Residual.
        //   Best Performance (agreed 17:27): Light-FP8 Residual on every pass. Not for path tracing.
        //   Path Tracing (Marcelo 17:49 / 18:04): the final pass on Full-FP8 Native - pass 1 at x1, the last pass at
        //     x2+ (Residual loses stability on quick camera moves with path tracing); pass 1 at x2+ Light-FP8 Native.
        {
            auto r411_apply = [&](int p1_x1, int p1_x2, int mid, int last, int res_p1, int res_mid, int res_last, unsigned passes_now)
            {
                const bool live_b = st.armed && st.nr_ok;
                int net_of[4] = {}, res_of[4] = {};
                for (unsigned i = 0; i < np; ++i)   // the ini first (R364), every key; pass 1 first (write_res reads NRS)
                {
                    const bool is_last = (np >= 2u && i + 1u == np);
                    net_of[i] = (i == 0u) ? p1_x1 : (is_last ? last : mid);
                    res_of[i] = (i == 0u) ? res_p1 : (is_last ? res_last : res_mid);
                    if (mgpu::gpu1::ui_ini_write(pm_net_key[i], net_of[i])) { pm_net_want[i] = net_of[i]; pm_net_file[i] = net_of[i]; }
                    if (write_res(i, res_of[i])) { pm_res_want[i] = res_of[i]; if (live_b) pm_res_file[i] = res_of[i]; }
                }
                if (mgpu::gpu1::ui_ini_write("NRPreset1x2", p1_x2)) pm_x2_want = p1_x2;   // R361: pass 1 while x2+ runs
                if (live_b)   // then the live requests (R363 / R364)
                {
                    for (unsigned i = 0; i < np; ++i)
                    {
                        mgpu::gpu1::ui_set_network(i, (i == 0u && passes_now >= 2u) ? p1_x2 : net_of[i]);
                        mgpu::gpu1::ui_set_resolution(i, res_of[i] == 1);
                    }
                }
            };
            const float r411_w = 200.0f;
            // R414 (Marcelo 22:11): Best Quality-Performance is a TOGGLE - a mode, green while on, red while off.
            // On: Light-FP8 on pass 1 at x1 and x2, Full-FP8 Residual on the last pass, and pass 1's resolution
            // follows the pass count (x1 Native - the Dragon Sword shape, the structure cap covers the strobe;
            // x2+ Residual - the 0.5.1 x2 preset). The bridge flips pass 1 on every x1 <-> x2 switch (ui_set_passes).
            // Any manual network / resolution change, Best Performance or Path Tracing turns it off.
            {
                const bool on = (pm_best_want == 1);
                const ImVec4 c = on ? ImVec4(0.18f, 0.62f, 0.30f, 1.0f) : ImVec4(0.72f, 0.24f, 0.24f, 1.0f);
                ImGui::PushStyleColor(ImGuiCol_Button, c);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, c);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, c);
                const bool clicked = ImGui::Button(on ? "Best Quality-Performance: ON##best" : "Best Quality-Performance: OFF##best",
                                                   ImVec2(r411_w + 60.0f, 0.0f));
                ImGui::PopStyleColor(3);
                if (clicked && !on)
                {
                    r411_apply(0, 0, 0, 1, (st.passes >= 2u) ? 1 : 0, 1, 1, st.passes);
                    (void)mgpu::gpu1::ui_ini_write_word("ResidualPass", "2");   // the 2nd pass Residual whatever NRS says
                    (void)mgpu::gpu1::ui_ini_write_word("Pass2", "nrs");
                    if (mgpu::gpu1::ui_ini_write_word("BestQuality", "1")) pm_best_want = 1;
                    mgpu::gpu1::ui_set_best(true);
                }
                else if (clicked && on) r414_best_off();
            }
            ImGui::SameLine();
            if (ImGui::Button("Best Performance", ImVec2(r411_w, 0.0f)))         { r414_best_off(); r411_apply(0, 0, 0, 0, 1, 1, 1, st.passes); }
            // R416 (Marcelo 22:53): Path Tracing goes to x2 by itself - pass 1 Light-FP8 Residual, pass 2 Full-FP8
            // NATIVE (Residual on the last pass loses stability with path tracing; at x1 it flickers slightly). Under
            // the two buttons, with the one warning. The help lines are gone: a status line says what runs.
            if (ImGui::Button("Path Tracing (x2)", ImVec2(r411_w, 0.0f)))
            {
                r414_best_off();
                mgpu::gpu1::ui_set_passes(2u);
                (void)mgpu::gpu1::ui_ini_write_word("Passes", "2");
                r411_apply(1, 0, 0, 1, 1, 1, 0, (st.max_passes >= 2u) ? 2u : 1u);   // a one-pass build stays x1
            }
            ImGui::SameLine();
            ImGui::TextDisabled("Path tracing at x1 flickers slightly.");
            if (st.armed && st.nr_ok)
            {   // R416: what runs now, one line
                unsigned va = 0, vb = 0, vc = 0, vd = 0;
                const bool vp = (sscanf_s(st.nr_dll_version, "%u.%u.%u.%u", &va, &vb, &vc, &vd) == 4);
                const bool small_ok = vp && (va > 310u || (va == 310u && (vb > 9u || (vb == 9u && vc >= 16u))));
                char now[200]; int at = snprintf(now, sizeof now, "Now: x%u", st.passes);
                for (unsigned i = 0; i < st.passes && i < 4u && at > 0 && at < (int)sizeof now; ++i)
                {
                    const int hint = st.nr_preset_any ? st.nr_preset_pass[i] : 0;
                    const char *net = (hint == 1) ? "Full-FP8" : (hint == 2) ? "Light-FP8" : (small_ok ? "Light-FP8" : "Full-FP8");
                    const char *res = (mgpu::residual::carries(i) || (st.nrs_on && ((st.nrs_pass_mask >> i) & 1u))) ? "Residual" : "Native";
                    at += snprintf(now + at, sizeof now - (size_t)at, "  |  pass %u %s %s", i + 1u, net, res);
                }
                ImGui::TextUnformatted(now);
            }
        }
        for (unsigned i = 0; i < np; ++i)
        {
            char lab[48];
            ImGui::Text("Pass %u", i + 1u);
            // Network row - LIVE (R363): the buttons show the network this pass runs right now (what its feature
            // was built with) and a click rebuilds the pass on the bridge thread before its next evaluates
            // (one CreateFeature, ~100-300 ms). The ini key is written too, so the next launch starts there:
            // pass 1 while two or more passes run writes NRPreset1x2 (the x1 value stays), else NRPreset<i>.
            ImGui::TextDisabled("Network");
            ImGui::SameLine(x0);
            const bool live = st.armed && st.nr_ok;
            // R407 (Marcelo 2026-11-15 18:10): not armed, pass 1 at x2+ showed NRPreset1 (its x1 network) although
            // NRPreset1x2 is what that pass runs - after Best Quality-Performance it read Full-FP8 while the file said
            // Light-FP8. Pass 1 at x2+ now shows and keeps NRPreset1x2. Armed, the built network is shown, as before.
            const bool x2p1 = (i == 0u && st.passes >= 2u);
            const int running = live ? ((st.nr_preset_pass[i] == 1) ? 1 : 0) : (x2p1 ? pm_x2_want : pm_net_want[i]);
            const char *key_now = x2p1 ? "NRPreset1x2" : pm_net_key[i];
            snprintf(lab, sizeof lab, "Light-FP8##net%u", i);
            if (pick(lab, running == 0, true, bw) && running != 0)
            {   r414_best_off();
                // R364: the ini FIRST, then the request - the rebuild writes ArmCrashed to the same file (R6d: WRITE FAILED x2)
                if (mgpu::gpu1::ui_ini_write(key_now, 0)) { if (x2p1) pm_x2_want = 0; else { pm_net_want[i] = 0; if (live) pm_net_file[i] = 0; } }
                if (live) mgpu::gpu1::ui_set_network(i, 0);
            }
            ImGui::SameLine(x0 + bw + gap);
            snprintf(lab, sizeof lab, "Full-FP8##net%u", i);
            if (pick(lab, running == 1, false, bw) && running != 1)
            {
                r414_best_off();
                if (mgpu::gpu1::ui_ini_write(key_now, 1)) { if (x2p1) pm_x2_want = 1; else { pm_net_want[i] = 1; if (live) pm_net_file[i] = 1; } }
                if (live) mgpu::gpu1::ui_set_network(i, 1);
            }
            ImGui::SetCursorPosX(x0); ImGui::TextDisabled("FPS+");
            ImGui::SameLine(x0 + bw + gap); ImGui::TextDisabled("FPS-");
            // R362: no "at x2+" pair here (Marcelo 09:31: noisy). NRPreset1x2 is set by Best Quality-Performance
            // and the ini; "Running now" shows the network pass 1 actually has at the current pass count.
            // Resolution row
            // Resolution row - LIVE too (R364): the buttons show whether the pass carries our residual right now
            // (residual::carries), a click flips the module for that pass and rebuilds its feature at the new
            // extent on the bridge thread; the ini is written first so the next launch starts there.
            // R366: no "pass 1 first" gate (Pass3 / Pass4 are read for any pass-1 setting now).
            // R367: on N01950's NRScale path the row works the same way, per pass, live - Residual = the NRScale
            // path on this pass, Native = a full pass (the stream flips his per-pass mask, no recreate). The ini
            // can only say "pass 1" or "every pass" for his path (NRSPass 1 | 2), so the file is written when the
            // live set matches one of those and left alone otherwise.
            const bool nrscale_here = live && st.nrs_on;
            const bool res_ok = true;
            const int res_running = live ? ((nrscale_here ? ((st.nrs_pass_mask >> i) & 1u) != 0u : mgpu::residual::carries(i)) ? 1 : 0)
                                         : pm_res_want[i];
            auto write_res_nrscale = [&](unsigned pass, int v)
            {
                const unsigned bit = 1u << pass;
                const unsigned all = (np >= 32u) ? ~0u : ((1u << np) - 1u);
                const unsigned m = v ? (st.nrs_pass_mask | bit) : (st.nrs_pass_mask & ~bit);
                if (m == all) (void)mgpu::gpu1::ui_ini_write("NRSPass", 2);
                else if (m == 1u) (void)mgpu::gpu1::ui_ini_write("NRSPass", 1);
            };
            ImGui::TextDisabled("Resolution");
            ImGui::SameLine(x0);
            ImGui::BeginDisabled(!res_ok);
            snprintf(lab, sizeof lab, "Residual Neural##res%u", i);
            if (pick(lab, res_running == 1, true, bw) && res_running != 1)
            {
                r414_best_off();
                if (nrscale_here) write_res_nrscale(i, 1);
                else if (write_res(i, 1)) { pm_res_want[i] = 1; if (live) pm_res_file[i] = 1; }
                if (live) mgpu::gpu1::ui_set_resolution(i, true);
            }
            ImGui::SameLine(x0 + bw + gap);
            snprintf(lab, sizeof lab, "Native##res%u", i);
            if (pick(lab, res_running == 0, false, bw) && res_running != 0)
            {
                r414_best_off();
                if (nrscale_here) write_res_nrscale(i, 0);
                else if (write_res(i, 0)) { pm_res_want[i] = 0; if (live) pm_res_file[i] = 0; }
                if (live) mgpu::gpu1::ui_set_resolution(i, false);
            }
            ImGui::EndDisabled();
            ImGui::SetCursorPosX(x0); ImGui::TextDisabled("FPS+");
            ImGui::SameLine(x0 + bw + gap); ImGui::TextDisabled("FPS-");
            if (nrscale_here && i + 1u == np) ImGui::TextDisabled("Residual here = N01950's NRScale path on that pass (NRScale is set this session).");
            if (!live && (pm_net_want[i] != pm_net_file[i] || pm_res_want[i] != pm_res_file[i] || (i == 0u && st.passes >= 2u && pm_x2_want != pm_x2_file))) differs = true;   // R407: pass 1 at x2+ too   // R363/R364: both live when armed
            if (i + 1u < np) ImGui::Spacing();
        }
        // R411 (0.6.0, Marcelo 2026-11-15 21:37-21:44): frame generation is ONE switch per generator. "DLSS Frame
        // Generation 2x" writes FrameGen=4 and the keys settled on Cyberpunk; FSR below it (Experimental) writes
        // FrameGen=3 with the same keys. Dynamic (FGDisplayCheck) stays, off by default. Every other frame-generation
        // key lives in mgpu.ini with its text (no checkbox: they cannot be operated by a reader who is not a native
        // English speaker). x3 / x4 (FGMulti) are ini-only and experimental. Both switches need a restart.
        {
            auto r411_fg_keys = []()
            {   // the word writer: the file, not the 12-slot mirror
                static const char *const k[7] = { "FGMulti", "FGPhase", "FGMvScaleNow", "FGMvUnit", "FGSkipCarry", "FGPace", "FGSkipJump" };
                static const char *const v[7] = { "2",       "75",      "1",            "1",        "1",           "1",      "0" };
                // U20: a key the file already has keeps its value (FGPace=5 and the multiplier chosen below would
                // otherwise go back to 1 and 2 each time the box is ticked). Only a key with no line gets the default.
                for (int j = 0; j < 7; ++j)
                {
                    char have[16] = {};
                    mgpu::gpu1::ui_ini_read_word(k[j], have, sizeof have);
                    if (have[0] == 0) (void)mgpu::gpu1::ui_ini_write_word(k[j], v[j]);
                }
            };
            ImGui::SeparatorText("Frame generation");
            bool fg_dlss = (pm_fg_want == 4);
            if (ImGui::Checkbox("DLSS Frame Generation", &fg_dlss))
            {
                if (fg_dlss) r411_fg_keys();
                if (mgpu::gpu1::ui_ini_write("FrameGen", fg_dlss ? 4 : 0)) pm_fg_want = fg_dlss ? 4 : 0;
            }
            {   // U20: the multiplier. Written to FGMulti; live from the next pair while frame generation runs, up to
                // what this session made textures for (with FGPace=5 that is always 4x).
                ImGui::Indent();
                ImGui::BeginDisabled(pm_fg_want != 4);
                const bool mul_live = mgpu::fg::on();
                const int mul_cap = mul_live ? mgpu::fg::ui_get(11) : 4;
                const int mul_now = mul_live ? mgpu::fg::ui_get(10) : pm_mul_want;
                const bool u32_auto_on = (u23_lock_get() == 2);   // U32: with the lock on Auto the choice below is the MOST it may use
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(u32_auto_on ? "Multiplier, up to" : "Multiplier");
                for (int m = 2; m <= 4; ++m)
                {
                    char lb[24];
                    snprintf(lb, sizeof lb, "%dx##u20mul", m);
                    ImGui::SameLine();
                    if (ImGui::RadioButton(lb, (u32_auto_on ? pm_mul_want : mul_now) == m))
                    {
                        char mv[4];
                        snprintf(mv, sizeof mv, "%d", m);
                        if (mgpu::gpu1::ui_ini_write_word("FGMulti", mv)) pm_mul_want = m;
                        g_u32_cap.store(m, std::memory_order_relaxed);
                        if (mul_live && (!u32_auto_on || mul_now > m)) (void)mgpu::fg::ui_set(10, m);
                    }
                }
                if (mul_live && pm_mul_want > mul_cap)
                    ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "%dx is saved; restart the game once to use it (this session goes up to %dx).", pm_mul_want, mul_cap);
                {   // U23: the lock. 2x free = always 2x; 3x free = 2x / 3x as the game's rate allows; 3x locked = always 3x.
                    const int pmin_us = mul_live ? mgpu::fg::ui_get(13) : 0;
                    const bool vrr = mul_live && mgpu::fg::ui_get(12) != 0 && pmin_us > 0;
                    const bool other_cap = (mgpu::t119::frame_cap() != 0 || mgpu::t119::frame_cap_sync() != 0);
                    const int lock_mode = u23_lock_get();   // U32: 0 off, 1 the chosen multiplier, 2 auto
                    const bool lock = (lock_mode != 0);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted("Rate lock");   // short: the three choices sit on this line and the box is narrow
                    static const char *const u32_lb[3] = { "Off##u32lock", "Lock##u32lock", "Auto##u32lock" };
                    for (int k = 0; k < 3; ++k)
                    {
                        ImGui::SameLine();
                        if (ImGui::RadioButton(u32_lb[k], lock_mode == k))
                        {
                            g_u23_lock.store(k, std::memory_order_relaxed);
                            if (k == 2) g_u32_restart.store(1, std::memory_order_relaxed);
                            (void)mgpu::gpu1::ui_ini_write_word("FGLock", k == 2 ? "2" : (k == 1 ? "1" : "0"));
                            if (k != 2 && mul_live && mul_now != pm_mul_want) (void)mgpu::fg::ui_set(10, pm_mul_want);   // leaving Auto: back to the chosen one
                        }
                    }
                    if (vrr)
                    {
                        const int su = u23_step_us(mul_now, pmin_us);
                        const double top = 1000000.0 / (double)pmin_us;
                        const double edge = top / (double)mul_now;
                        if (su > 0 && lock_mode == 2 && !other_cap)
                        {
                            ImGui::TextDisabled("Auto: %dx now%s - game held at %.1f fps = %.0f on the display.",
                                                mul_now, g_u32_trial.load(std::memory_order_relaxed) != 0 ? " (on trial)" : "",
                                                1000000.0 / (double)su, (double)mul_now * 1000000.0 / (double)su);
                            ImGui::TextDisabled("Picks the lowest multiplier the game keeps up with, up to %dx.", pm_mul_want);
                        }
                        else if (su > 0 && lock && !other_cap)
                            ImGui::TextDisabled("On: the game is held at %.1f fps in play (menus are not held) = %.0f fps on the display, always %dx.",
                                                1000000.0 / (double)su, (double)mul_now * 1000000.0 / (double)su, mul_now);
                        else if (su > 0 && lock)
                            ImGui::TextDisabled("FrameCap / FrameCapSync is set in mgpu.ini: that cap is used, not this one.");
                        else if (su > 0)
                            ImGui::TextDisabled("Off: %dx while the game is under %.0f fps, %dx above it (the display's top rate is %.0f).",
                                                mul_now, edge, mul_now - 1, top);
                    }
                    else if (mul_live)
                        ImGui::TextDisabled("The lock works with VRR pacing (FGPace=5) only.");
                }
                ImGui::EndDisabled();
                ImGui::Unindent();
            }
            {
                ImGui::Indent();
                const bool dyn_live = mgpu::fg::on();
                bool dv = dyn_live ? (mgpu::fg::ui_get(4) != 0) : (pm_dyn_file != 0);
                if (ImGui::Checkbox("Dynamic: off when the display can't show 2x", &dv))
                {
                    const int r395_now = dyn_live ? mgpu::fg::ui_set(4, dv ? 1 : 0) : (dv ? 1 : 0);
                    if (mgpu::gpu1::ui_ini_write_word("FGDisplayCheck", r395_now == 1 ? "1" : "0")) pm_dyn_file = r395_now;
                }
                ImGui::Unindent();
            }
            bool fg_fsr = (pm_fg_want == 3);
            if (ImGui::Checkbox("FSR Frame Generation (Experimental)", &fg_fsr))
            {
                if (fg_fsr) r411_fg_keys();
                if (mgpu::gpu1::ui_ini_write("FrameGen", fg_fsr ? 3 : 0)) pm_fg_want = fg_fsr ? 3 : 0;
            }
            if (pm_fg_want != pm_fg_file) differs = true;
            {   // R412 (Marcelo 21:57): 0.6.0 ships PresentVsync=0; on a display without VRR that can tear
                bool vs = (pm_vs_want == 1);
                if (ImGui::Checkbox("VSync on the bridge window (no tearing, more latency)", &vs))
                {
                    if (mgpu::gpu1::ui_ini_write_word("PresentVsync", vs ? "1" : "0")) pm_vs_want = vs ? 1 : 0;
                }
                if (pm_vs_want != pm_vs_file) differs = true;
            }
            if (mgpu::fg::on())
            {   // R395: what the display check sees
                int r395_disp = 0, r395_would = 0;
                const int r395_st = mgpu::fg::ui_display_check(&r395_disp, &r395_would);
                if (r395_st == 1)
                    ImGui::TextDisabled("frame generation is off: the display shows %d frames a second, 2x would be %d", r395_disp, r395_would);
                else if (r395_st >= 2)
                    ImGui::TextDisabled("frame generation at %dx: the display shows %d frames a second", r395_st, r395_disp);
            }
        }
        {   // U30 (local build): how the bridge reads the game's DLSS calls. The standard route (the calibrator's import
            // swap) sees them on most titles; on some (Jedi: Survivor) it sees none, the bridge then guesses the vectors
            // and the picture ghosts heavily. NgxHook=1 (R377, the inline hook on _nvngx.dll) sees them there. The key is
            // read once at the start, so the box writes the file and says so; the line above it says what THIS session saw.
            static int u30_file = -1;   // the file's NgxHook (panel thread)
            if (u30_file < 0) u30_file = u26_ini_int("NgxHook", 0, 0, 1);
            ImGui::SeparatorText("The game's DLSS calls");
            const bool u30_alt = mgpu::altngx::wanted();
            const unsigned long long u30_ev = mgpu::calibrator::feature_evaluates();
            if (u30_ev != 0ull)
                ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.45f, 1.0f), "Seen this session: %llu (%s). The bridge has the game's own vectors.",
                                   u30_ev, u30_alt ? "alternative hook" : "standard route");
            else
            {
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "None seen this session (%s).", u30_alt ? "alternative hook" : "standard route");
                ImGui::TextDisabled("Normal in menus and with DLSS off in the game. In play with DLSS on it means the bridge is guessing");
                ImGui::TextDisabled("the vectors (heavy ghosting): switch the box below and start the game again.");
            }
            bool u30_want = (u30_file == 1);
            if (ImGui::Checkbox("Alternative DLSS hook (applies at the next start)", &u30_want))
                if (mgpu::gpu1::ui_ini_write_word("NgxHook", u30_want ? "1" : "0")) u30_file = u30_want ? 1 : 0;
            if ((u30_file == 1) != u30_alt)
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "Saved. Start the game again to use it.");
            ImGui::TextDisabled("Leave it off for a game whose calls are seen without it.");
        }
        {   // U26: what is drawn on the bridge picture. Live; written to mgpu.ini.
            u26_load();
            ImGui::SeparatorText("On-screen display");
            bool o_fps = g_u26_fps.load(std::memory_order_relaxed) != 0, o_game = g_u26_game.load(std::memory_order_relaxed) != 0;
            bool o_ft = g_u26_ft.load(std::memory_order_relaxed) != 0, o_lat = g_u26_lat.load(std::memory_order_relaxed) != 0;
            if (ImGui::Checkbox("FPS on the display (frames shown per second)", &o_fps)) u26_set("OsdFps", g_u26_fps, o_fps ? 1 : 0);
            if (ImGui::Checkbox("Frame time", &o_ft)) u26_set("OsdFrameTime", g_u26_ft, o_ft ? 1 : 0);
            if (ImGui::Checkbox("Game FPS (frames the game renders)", &o_game)) u26_set("OsdGameFps", g_u26_game, o_game ? 1 : 0);
            if (ImGui::Checkbox("Latency: render latency (PC latency to the display)", &o_lat)) u26_set("OsdLatency", g_u26_lat, o_lat ? 1 : 0);
            if (o_lat)
            {
                const int us = g_u26_lat_us.load(std::memory_order_relaxed);
                const int ls = g_u26_lat_state.load(std::memory_order_relaxed);
                if (us >= 0)
                {
                    {   // U35
                        const int u35_rl = g_u26_rl_us.load(std::memory_order_relaxed);
                        if (u35_rl >= 0)
                            ImGui::TextDisabled("Render latency %.1f ms: the game's card, from the frame entering the render queue to GPU finished.",
                                                (double)u35_rl / 1000.0);
                    }
                    ImGui::TextDisabled("Game's card in full: %.1f ms = simulation %.1f + render submit %.1f + present %.1f + driver %.1f + render queue %.1f + GPU render %.1f",
                                        (double)us / 1000.0, (double)g_u26_stage_us[0].load() / 1000.0, (double)g_u26_stage_us[1].load() / 1000.0,
                                        (double)g_u26_stage_us[2].load() / 1000.0, (double)g_u26_stage_us[3].load() / 1000.0,
                                        (double)g_u26_stage_us[4].load() / 1000.0, (double)g_u26_stage_us[5].load() / 1000.0);
                    ImGui::TextDisabled("(stages overlap, so they do not add up exactly). This is the driver's report for the game's card.");
                    const int u27_tot = u27_total_us(), u27_pre = g_u26_pre_us.load(std::memory_order_relaxed);
                    if (u27_tot >= 0)
                    {
                        ImGui::TextDisabled("PC latency, in brackets on the picture: %.1f ms to the display = %.1f (simulation start to the game's present)",
                                            (double)u27_tot / 1000.0, (double)u27_pre / 1000.0);
                        ImGui::TextDisabled("+ %.1f (from there to the bridge showing that frame: GPU render, transfer, neural passes, frame generation).",
                                            (double)(u27_tot - u27_pre) / 1000.0);
                        ImGui::TextDisabled("Counted from the simulation start to the bridge's present call. NVIDIA's overlay also adds the");
                        ImGui::TextDisabled("average wait of an input for the next frame and the present-to-scanout time, so it reads a little higher.");
                    }
                    else
                        ImGui::TextDisabled("No PC latency yet (it needs frame generation on the bridge and frames flowing).");
                }
                else
                    ImGui::TextDisabled(ls == 2 ? "No figure: nvapi64.dll / its latency entry was not found."
                                      : ls == 3 ? "No figure: the driver refused the latency call."
                                      : ls == 4 ? "No figure yet: the driver has no frame report for the game (is Reflex on in the game?)."
                                                : "Waiting for the first report...");
            }
            int o_corner = g_u26_corner.load(std::memory_order_relaxed);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Corner");
            static const char *const u26_cn[4] = { "top left##u26c", "top right##u26c", "bottom left##u26c", "bottom right##u26c" };
            for (int k = 0; k < 4; ++k)
            {
                ImGui::SameLine();
                if (ImGui::RadioButton(u26_cn[k], o_corner == k)) u26_set("OsdCorner", g_u26_corner, k);
            }
            int o_scale = g_u26_scale10.load(std::memory_order_relaxed);
            if (ImGui::SliderInt("Size (x0.1)##u26s", &o_scale, 3, 60)) g_u26_scale10.store(o_scale < 3 ? 3 : (o_scale > 60 ? 60 : o_scale), std::memory_order_relaxed);   // U37: Ctrl+click can type any number
            if (ImGui::IsItemDeactivatedAfterEdit()) u26_set("OsdScale", g_u26_scale10, g_u26_scale10.load(std::memory_order_relaxed));
            if (void *brt = g_u26_rt_bridge.load(std::memory_order_relaxed))
            {   // ReShade's own counter on the bridge picture: its switch lives in ReShade2.ini, read when that runtime starts
                bool rs_fps = false;
                (void)reshade::get_config_value(reinterpret_cast<reshade::api::effect_runtime *>(brt), "OVERLAY", "ShowFPS", rs_fps);
                if (ImGui::Checkbox("ReShade's own FPS counter on the bridge picture (applies at the next start)", &rs_fps))
                {
                    auto *r = reinterpret_cast<reshade::api::effect_runtime *>(brt);
                    reshade::set_config_value(r, "OVERLAY", "ShowFPS", rs_fps);
                    if (!rs_fps)
                    {
                        reshade::set_config_value(r, "OVERLAY", "ShowFrameTime", false);
                        reshade::set_config_value(r, "OVERLAY", "ShowClock", false);
                    }
                }
            }
        }
        // R363: NRPreset1x2 is live too (the Best button applies it through ui_set_network)
        if (differs)
            ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                               "Restart the game once to apply.");

        // ---- Running now: the arm's own state, not the file ----
        ImGui::SeparatorText("Running now");
        if (!st.armed)
            ImGui::TextDisabled("Not armed yet.");
        else if (!st.nr_ok)
            ImGui::TextDisabled("Neural stage not running (transport only).");
        else
        {
            // the DLL's default network: small from 310.9.16, big before it
            unsigned va = 0, vb = 0, vc = 0, vd = 0;
            const bool vparsed = (sscanf_s(st.nr_dll_version, "%u.%u.%u.%u", &va, &vb, &vc, &vd) == 4);
            const bool small_ok = vparsed && (va > 310u || (va == 310u && (vb > 9u || (vb == 9u && vc >= 16u))));
            (void)small_ok; (void)vparsed;   // R416: the per-pass lines moved up, under the preset buttons ("Now: ...")
            ImGui::Text("StageCopy %s | frame generation %s | DLSS-NR DLL %s",
                        st.stage_on ? "on" : "off", st.fg_on ? "on" : "off", st.nr_dll_version);
        }
    }

    bool neural = st.neural;
    if (ImGui::Checkbox("neural stage", &neural))
        mgpu::gpu1::ui_set_neural(neural);
    ImGui::SameLine();
    ImGui::TextDisabled(st.nr_ok ? "(running)" : "(transport only)");

    // ---- R219: EXPERIMENTAL SETTINGS (operator, 2026-10-04) ----
    //
    // Behind a toggle that is off by default, so it is clear these are not
    // something to bother with yet. Crop: Off | On (crop, the key switches it
    // and the whole frame) | Auto crop (CropAuto=1: whole frame while the game
    // has no motion vectors, which is also why it does not work with the
    // game's frame generation). Written to mgpu.ini and read at arm, so before
    // arm it applies to this session and after arm on the next launch. The
    // size (ScaleStep) and the key (CropKey) stay in mgpu.ini.
    {
        static bool show_exp = false;
        static bool crop_loaded = false;
        static unsigned want_mode = 0u;
        static bool want_auto = true;
        if (!crop_loaded)
        {
            crop_loaded = true;
            mgpu::gpu1::ui_ini_read_crop(want_mode, want_auto);
        }
        ImGui::Checkbox("Experimental settings", &show_exp);
        if (show_exp)
        {
            ImGui::SeparatorText("Crop");
            // R216 turns crop off at arm whenever super resolution is on: the file
            // asks for it (only 1 turns it on, as the reader has it) and, once the
            // stream runs, it actually started - arm can refuse it (Passes above
            // 1, Subrect), and then crop runs.
            const bool sr_ini = (mgpu::gpu1::ui_ini_read("SRUpscale", 0) == 1) &&
                                (!st.armed || st.sr_on);
            // ScaleMode=whole set by hand selects no radio.
            int crop_i = (want_mode == 0u) ? 0 : ((want_mode == 1u) ? (want_auto ? 2 : 1) : -1);
            ImGui::BeginDisabled(sr_ini);
            if (ImGui::RadioButton("Off##crop", &crop_i, 0))
            {
                // The panel follows the file: it changes only when the write lands.
                if (mgpu::gpu1::ui_ini_write("ScaleMode", 0)) want_mode = 0u;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("On##crop", &crop_i, 1))
            {
                if (mgpu::gpu1::ui_ini_write("CropAuto", 0))
                {
                    want_auto = false;
                    if (mgpu::gpu1::ui_ini_write("ScaleMode", 1)) want_mode = 1u;
                }
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("Auto crop##crop", &crop_i, 2))
            {
                if (mgpu::gpu1::ui_ini_write("CropAuto", 1))
                {
                    want_auto = true;
                    if (mgpu::gpu1::ui_ini_write("ScaleMode", 1)) want_mode = 1u;
                }
            }
            ImGui::TextDisabled("Auto crop does not work with frame generation.");
            ImGui::EndDisabled();
            // R165's rule: the restart line only while the file differs from
            // what this session armed with.
            if (sr_ini)
                ImGui::TextDisabled("Crop runs with DLSS Super Resolution on GPU 1 off.");
            else if (st.armed && st.crop_ini_ok && (want_mode != st.crop_ini_mode ||
                                  (want_mode == 1u && want_auto != st.crop_ini_auto)))
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                                   "Restart the game once to apply.");

            // R362: the R319 "2nd pass (x2)" Medium / Light / Full block was here. The top-level "Pass settings"
            // (R355) sets the same keys (Residual Neural = Medium, Native = Full); Light (ResidualRender=1, the
            // residual at the game's render size) stays an ini key, documented there. Marcelo 09:26: two x2 settings
            // in one panel.
            // ---- R321: Pass 1 scale (NRS, N01950's R299 path) - Option A, one residual at a time ----
            // On  = NRScale=0.75 + NRScaleResolveDepth=0 (C5: N01950's default + Dom's fix).
            // Off = NRScale=0 (no key-removal writer; R299 needs a scale above 0.05 to turn on, so 0
            //       is off, as an absent line is). While it is on, the residual 2nd pass stays off
            //       (R316) and x2 runs the full native 2nd pass. Read at arm: restart.
            {
                static bool nrs_loaded = false;
                static bool nrs_file = false, nrs_want = false;
                if (!nrs_loaded)
                {
                    nrs_loaded = true;
                    char v[32] = {};
                    mgpu::gpu1::ui_ini_read_word("NRScale", v, sizeof v);
                    nrs_file = (v[0] != 0 && atof(v) > 0.05);
                    nrs_want = nrs_file;
                }
                ImGui::SeparatorText("Pass 1 scale (NRS)");
                int pick = nrs_want ? 1 : 0;
                bool changed = false;
                if (ImGui::RadioButton("Off##nrs1", &pick, 0)) changed = true;
                ImGui::SameLine();
                if (ImGui::RadioButton("On##nrs1", &pick, 1)) changed = true;
                if (changed && (pick == 1) != nrs_want)
                {
                    bool ok = true;
                    if (pick == 1)
                        ok = mgpu::gpu1::ui_ini_write_float("NRScale", 0.75f) &&
                             mgpu::gpu1::ui_ini_write("NRScaleResolveDepth", 0);
                    else
                        ok = mgpu::gpu1::ui_ini_write_float("NRScale", 0.0f);
                    if (ok) nrs_want = (pick == 1);
                }
                ImGui::TextDisabled("Pass 1 runs at 0.75 and adds its detail back at full size.");
                ImGui::TextDisabled("While it is on, x2 runs the full 2nd pass.");
                if (nrs_want != nrs_file)
                    ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                                       "Restart the game once to apply.");
            }

            // ---- R219-2: 16-bit colour (R208, NRInput16 / NRInput16Power) ----
            // Read at arm like crop. nr16 is on only for NRInput16=4 and takes a
            // power of 1.0-3.0, else 2.2. The slider writes when it is let go,
            // not on every frame of the drag.
            static bool n16_loaded = false;
            static bool want_n16 = false;
            static float want_pw = 2.2f, file_pw = 2.2f;
            if (!n16_loaded)
            {
                n16_loaded = true;
                // nr16's own reader, so the panel parses exactly what arm will.
                mgpu::nr16::ini_file_values(want_n16, file_pw);
                want_pw = file_pw;
            }
            ImGui::SeparatorText("16-bit colour");
            bool n16 = want_n16;
            if (ImGui::Checkbox("16-bit colour", &n16))
            {
                if (mgpu::gpu1::ui_ini_write("NRInput16", n16 ? 4 : 0)) want_n16 = n16;
            }
            ImGui::BeginDisabled(!want_n16);
            // AlwaysClamp: a CTRL+click typed value stays in nr16's 1.0-3.0.
            ImGui::SliderFloat("power##n16", &want_pw, 1.0f, 3.0f, "%.2f",
                               ImGuiSliderFlags_AlwaysClamp);
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                if (mgpu::gpu1::ui_ini_write_float("NRInput16Power", want_pw)) file_pw = want_pw;
                else want_pw = file_pw;
            }
            ImGui::EndDisabled();
            ImGui::TextDisabled("Runs with x1, Super Resolution off and crop off.");
            if (st.armed && st.n16_ini_ok &&
                (want_n16 != st.n16_ini_on ||
                 (want_n16 && (file_pw - st.n16_ini_power > 0.005f ||
                               st.n16_ini_power - file_pw > 0.005f))))
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                                   "Restart the game once to apply.");

            // ---- Frame generation (D2.0 NR2 / NR3), moved here (2026-10-08) ----
            // Live switches on fg_map's own state, as before; each change is
            // now also written to mgpu.ini (NRFrameFilter, NRFrameKeep), so it
            // is the launch default from the next start. Off by default (the
            // shipped mgpu.ini has no NRFrameFilter). With frame generation on,
            // NRFrameFilter=1 crashed Dawnwalker at the bridge start on some
            // launches (2026-10-08) - hence the warning. Mode 1 (the read-only
            // map) stays ini-only: the radios show none selected while it runs.
            ImGui::SeparatorText("The game's own frame generation (filter)");   // R411: not the bridge's frame generation above
            ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                               "Warning: may crash the game at startup. Off by default.");
            int fm = mgpu::fgmap::ui_mode();
            if (ImGui::RadioButton("off##fg", &fm, 0))
            { mgpu::fgmap::ui_set_mode(0); (void)mgpu::gpu1::ui_ini_write("NRFrameFilter", 0); }
            ImGui::SameLine();
            if (ImGui::RadioButton("fix vectors##fg", &fm, 2))
            { mgpu::fgmap::ui_set_mode(2); (void)mgpu::gpu1::ui_ini_write("NRFrameFilter", 2); }
            ImGui::SameLine();
            if (ImGui::RadioButton("fix + thin##fg", &fm, 3))
            { mgpu::fgmap::ui_set_mode(3); (void)mgpu::gpu1::ui_ini_write("NRFrameFilter", 3); }
            if (fm == 3)
            {
                int n = (int)mgpu::fgmap::ui_keep();
                if (ImGui::SliderInt("keep 1 generated frame in", &n, 2, 8))
                    mgpu::fgmap::ui_set_keep((unsigned)n);
                if (ImGui::IsItemDeactivatedAfterEdit())
                    (void)mgpu::gpu1::ui_ini_write("NRFrameKeep", (int)mgpu::fgmap::ui_keep());
            }
            if (fm == 1)
                ImGui::TextDisabled("Map only (NRFrameFilter=1): reading, not acting.");
            bool fg_now = false;
            unsigned long long reused = 0, thinned = 0;
            mgpu::fgmap::ui_counters(fg_now, reused, thinned);
            char fl[200];
            snprintf(fl, sizeof fl, "frame generation %s   reused %llu   thinned %llu",
                     fg_now ? "ACTIVE" : "not seen", reused, thinned);
            ImGui::TextUnformatted(fl);
            ImGui::TextDisabled("fix: one presented step of motion on every frame; a frame without a");
            ImGui::TextDisabled("fresh vector binds the kept one. thin: evaluate 1 generated frame in N.");
            if (st.mvec_mode != 3)
                ImGui::TextDisabled("Needs MVec=3 (the game's own vectors). This run is not.");
        }
    }

    // ---- Intensity ----
    ImGui::SeparatorText("Intensity");
    int pr = st.preset;
    if (ImGui::RadioButton("manual", &pr, 0))       mgpu::gpu1::ui_set_preset(0);
    ImGui::SameLine();
    if (ImGui::RadioButton("front-loaded", &pr, 1)) mgpu::gpu1::ui_set_preset(1);
    ImGui::SameLine();
    if (ImGui::RadioButton("back-loaded", &pr, 2))  mgpu::gpu1::ui_set_preset(2);

    float all = st.intensity[0];
    if (ImGui::SliderFloat("all passes", &all, 0.0f, 2.0f, "%.2f"))
        mgpu::gpu1::ui_set_intensity(0, all);
    if (ImGui::IsItemDeactivatedAfterEdit())   // R300n: persist once, on release
        mgpu::gpu1::ui_persist_intensity(0, all);
    for (unsigned i = 0; i < st.passes && i < st.max_passes; ++i)
    {
        char lab[24];
        snprintf(lab, sizeof lab, "pass %u", i + 1);
        float v = st.intensity[i];
        if (ImGui::SliderFloat(lab, &v, 0.0f, 2.0f, "%.2f"))
            mgpu::gpu1::ui_set_intensity(i + 1, v);
        if (ImGui::IsItemDeactivatedAfterEdit())   // R300n
            mgpu::gpu1::ui_persist_intensity(i + 1, v);
    }
    if (st.passes == 1)
        ImGui::TextDisabled("At x1 the three shapes are identical - there is one pass to shape.");

    // ---- U33: the look of the Residual passes ----
    // The Residual button in "Pass settings" runs residual.cpp, whose three look values were file-only
    // (ResidualGain / ResidualSharpness / ResidualColor). The "Neural scale" section further down belongs
    // to the other path (NRScale) and never shows for these passes.
    {
        bool u33_any = false;
        for (unsigned i = 0; i < st.passes && i < st.max_passes; ++i)
            if (mgpu::residual::carries(i)) u33_any = true;
        if (u33_any)
        {
            ImGui::SeparatorText("Residual passes");
            static const char *const u33_lab[3] = { "detail gain##u33", "sharpness##u33", "colour strength##u33" };
            static const char *const u33_key[3] = { "ResidualGain", "ResidualSharpness", "ResidualColor" };
            static const char *const u33_btn[3] = { "default##u33g", "default##u33s", "default##u33c" };
            static const float u33_top[3] = { 2.0f, 1.0f, 1.0f };
            static const float u33_def[3] = { 1.00f, 0.00f, 0.90f };
            for (int k = 0; k < 3; ++k)
            {
                float v = mgpu::residual::look_get(k);
                ImGui::SetNextItemWidth(200.0f);
                if (ImGui::SliderFloat(u33_lab[k], &v, 0.0f, u33_top[k], "%.2f"))
                    mgpu::residual::look_set(k, v);
                if (ImGui::IsItemDeactivatedAfterEdit())   // the file once, when the slider is let go
                    (void)mgpu::gpu1::ui_ini_write_float(u33_key[k], mgpu::residual::look_get(k));
                ImGui::SameLine();
                if (ImGui::SmallButton(u33_btn[k]))
                {
                    mgpu::residual::look_set(k, u33_def[k]);
                    (void)mgpu::gpu1::ui_ini_write_float(u33_key[k], u33_def[k]);
                }
            }
            ImGui::TextDisabled("Colour strength 0 keeps the game's own colours: the model changes brightness only.");
            ImGui::TextDisabled("Live, for every pass set to Residual. Saved to mgpu.ini.");
        }
    }

    // ---- U42: the same look values for the NATIVE passes ----
    // A Native pass ran the model's picture as it came. With any of these off neutral the pass's output is
    // input + controlled(model - input), at full size (residual::native_before / native_after).
    {
        bool u42_any = false;
        for (unsigned i = 0; i < st.passes && i < st.max_passes; ++i)
            if (!mgpu::residual::carries(i)) u42_any = true;
        if (u42_any && !st.nrs_on)
        {
            ImGui::SeparatorText("Native passes");
            static const char *const u42_lab[3] = { "detail gain##u42", "sharpness##u42", "colour strength##u42" };
            static const char *const u42_key[3] = { "NativeGain", "NativeSharpness", "NativeColor" };
            static const char *const u42_btn[3] = { "default##u42g", "default##u42s", "default##u42c" };
            static const float u42_top[3] = { 2.0f, 1.0f, 1.0f };
            static const float u42_def[3] = { 1.00f, 0.00f, 1.00f };
            for (int k = 0; k < 3; ++k)
            {
                float v = mgpu::residual::look_get(3 + k);
                ImGui::SetNextItemWidth(200.0f);
                if (ImGui::SliderFloat(u42_lab[k], &v, 0.0f, u42_top[k], "%.2f"))
                    mgpu::residual::look_set(3 + k, v);
                if (ImGui::IsItemDeactivatedAfterEdit())
                    (void)mgpu::gpu1::ui_ini_write_float(u42_key[k], mgpu::residual::look_get(3 + k));
                ImGui::SameLine();
                if (ImGui::SmallButton(u42_btn[k]))
                {
                    mgpu::residual::look_set(3 + k, u42_def[k]);
                    (void)mgpu::gpu1::ui_ini_write_float(u42_key[k], u42_def[k]);
                }
            }
            ImGui::TextDisabled("Colour strength 0 keeps the game's own colours: the model changes brightness only.");
            ImGui::TextDisabled("Gain is how much of the model's change is kept. 1 / 0 / 1 = the pass as it was.");
            ImGui::TextDisabled("Live, for every pass set to Native. Saved to mgpu.ini.");
        }
    }

    // ---- View ----
    ImGui::SeparatorText("View");
    int pm = st.present_mode;
    if (ImGui::RadioButton("output", &pm, 0)) mgpu::gpu1::ui_set_present_mode(0);
    ImGui::SameLine();
    if (ImGui::RadioButton("input", &pm, 1))  mgpu::gpu1::ui_set_present_mode(1);
    ImGui::SameLine();
    if (ImGui::RadioButton("split", &pm, 2))  mgpu::gpu1::ui_set_present_mode(2);
    float sp = st.split_pos;
    if (ImGui::SliderFloat("seam", &sp, 0.0f, 1.0f, "%.2f"))
        mgpu::gpu1::ui_set_split_pos(sp);
    if (ImGui::IsItemDeactivatedAfterEdit())   // R300n
        mgpu::gpu1::ui_persist_split_pos(sp);
    ImGui::TextDisabled("Split: input left of the seam, output right, same frame.");
    ImGui::TextDisabled("CTRL+ALT+LEFT/RIGHT move it with no overlay open (SHIFT = coarse).");

    // ---- T1.1 Frame pacing (Dom; only when the ini has a FrameCap line) ----
    if (mgpu::t119::frame_cap_present())
    {
        ImGui::SeparatorText("Frame pacing");
        int frame_cap = mgpu::t119::frame_cap();
        bool cap_on = frame_cap >= 20;
        if (ImGui::Checkbox("synchronized FPS cap", &cap_on))
        {
            frame_cap = cap_on ? (frame_cap >= 20 ? frame_cap : 80) : 0;
            mgpu::t119::set_frame_cap(frame_cap);
            mgpu::gpu1::ui_ini_write("FrameCap", frame_cap);
        }
        if (cap_on)
        {
            if (frame_cap < 20) frame_cap = 80;
            if (ImGui::SliderInt("target FPS", &frame_cap, 30, 240))
            {
                mgpu::t119::set_frame_cap(frame_cap);
                mgpu::gpu1::ui_ini_write("FrameCap", frame_cap);
            }
            ImGui::TextDisabled("Caps the GAME present and MGPU production together; it never caps GPU 1 alone.");
        }
    }

    // ---- Counters ----
    if (st.armed)
    {
        ImGui::SeparatorText("Counters");
        char c1[200];
        snprintf(c1, sizeof c1,
                 "produced %llu  consumed %llu  dropped %llu  overrun %llu  skipped %llu",
                 st.produced, st.consumed, st.dropped, st.overrun, st.skipped);
        ImGui::TextUnformatted(c1);
        if (st.overrun != 0)
            ImGui::TextDisabled("Overrun climbing = GPU 1 is past its budget at this pass count.");
    }

    // ---- Live ----
    //
    // EVERY NUMBER HERE IS THE ONE ITS END-OF-RUN LOG LINE PRINTS, over the
    // same divisor. If the panel and the log ever disagree, the panel is wrong
    // and it is a bug, not a second opinion.
    if (st.armed)
    {
        ImGui::SeparatorText("Live");
        char lv[260];

        // [OURS] 2026-10-12. THE OPERATOR WAS RIGHT ABOUT THIS PAIR. "GPU 1" counts what
        // the consumer FINISHED, and a finished frame is not necessarily a shown one, so
        // it reads high. The displayed cadence is the bridge's own present ring - and it
        // is given as percentiles, because an average hides the stalls an eye notices.
        if (st.nrs_on)   // R299: the new readout only with NRScale set; main's line otherwise
            snprintf(lv, sizeof lv, "ON SCREEN  %.1f fps   p50 %.2f ms   p99 %.2f ms   1%% low %.2f ms   (n=%u)",
                     st.present_fps, st.present_p50_ms, st.present_p99_ms, st.present_low1_ms, st.present_n);
        else
            snprintf(lv, sizeof lv, "fps   game %.1f   GPU 1 %.1f",
                     st.fps_produced, st.fps_consumed);
        ImGui::TextUnformatted(lv);
        if (st.nrs_on)
        {
            snprintf(lv, sizeof lv, "game render %.1f   GPU 1 finished %.1f   (neither is what you see)",
                     st.fps_produced, st.fps_consumed);
            ImGui::TextDisabled(lv);
        }
        if (mgpu::t119::panel_stats())   // T1.17 (PanelStats=1): derived, not measured
        {
            snprintf(lv, sizeof lv, "frame interval (derived)   game %.2f ms   GPU 1 %.2f ms",
                     st.fps_produced > 0.0 ? 1000.0 / st.fps_produced : 0.0,
                     st.fps_consumed > 0.0 ? 1000.0 / st.fps_consumed : 0.0);
            ImGui::TextUnformatted(lv);
            ImGui::TextDisabled("Derived from sealed/consumed rates; not actual Present frametime.");
            snprintf(lv, sizeof lv, "transport payload  requested %.2f GiB/s   consumed-equivalent %.2f GiB/s",
                     st.bus_requested_mib_s / 1024.0, st.bus_consumed_mib_s / 1024.0);
            ImGui::TextUnformatted(lv);
            ImGui::TextDisabled("Derived from slot bytes x frame rate; NOT a hardware PCIe throughput counter.");
            unsigned long long mvn = 0;
            for (unsigned q = 0; q < 8; ++q) mvn += st.mv_age[q];
            if (mvn != 0)
            {
                const double a1 = 100.0 * (double)st.mv_age[0] / (double)mvn;
                const double a2 = 100.0 * (double)st.mv_age[1] / (double)mvn;
                unsigned long long a3n = 0; for (unsigned q = 2; q < 8; ++q) a3n += st.mv_age[q];
                const double a3 = 100.0 * (double)a3n / (double)mvn;
                snprintf(lv, sizeof lv, "MV frame age  1: %.1f%%   2: %.1f%%   3+: %.1f%%   worst %llu",
                         a1, a2, a3, st.mv_age_worst);
                if (a1 < 90.0) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", lv);
                else ImGui::TextUnformatted(lv);
            }
        }
        if (st.fps_consumed + 1.0 < st.fps_produced)
            ImGui::TextDisabled("GPU 1 behind the game - frames are being skipped, not dropped.");

        // ---- [OURS] the neural scale, live (2026-10-12) ----
        if (st.nrs_on)   // R299: the whole section only with NRScale set
        {
            ImGui::SeparatorText("Neural scale (our own path)");
            float sc = st.nrs_scale;
            ImGui::SetNextItemWidth(200.0f);
            // 2026-10-12: the top of the range is 1.00 now. Above it the snippet would need a
            // larger FEATURE, and rebuilding a feature leaks NGX memory it never returns
            // (measured: +1.5-2.4 GB per rebuild). Below it, a change only resizes our own
            // two scratch textures, so dragging this is free.
            const float nr_top = (st.nrs_cap > 1.0f) ? st.nrs_cap : 1.0f;   // ini NRScaleCap
            if (ImGui::SliderFloat("NRScale", &sc, 0.30f, nr_top, "%.2f"))
                mgpu::gpu1::ui_nrs_stage(sc);
            ImGui::SameLine();
            // A per-knob way back. The operator pulled a slider too far and could not remember
            // where it started; asking a log file for the default is not a user interface.
            if (ImGui::SmallButton("default##nrs_scale")) mgpu::gpu1::ui_nrs_stage(0.75f);
            ImGui::TextDisabled("Applied on the next frame; rebuilds the feature in place (~0.3 s, one Reset frame).");
            snprintf(lv, sizeof lv, "work %ux%u  ->  native %ux%u    rebuilds %llu   last %.1f s ago",
                     st.nrs_work_w, st.nrs_work_h, st.nrs_native_w, st.nrs_native_h,
                     st.nrs_rebuilds, st.since_rebuild_ms / 1000.0);
            ImGui::TextUnformatted(lv);
            if (st.nrs_probe_d >= 0.0)
                snprintf(lv, sizeof lv, "neural effect   mean|composite-native| = %.4f", st.nrs_probe_d);
            else
                snprintf(lv, sizeof lv, "neural effect   (set NRProbe=1 in mgpu.ini to measure it)");
            ImGui::TextUnformatted(lv);
            float g = st.nrs_gain, sh = st.nrs_sharpness, co = st.nrs_color;
            int   mo = (int)st.nrs_mode;
            ImGui::SetNextItemWidth(200.0f);
            if (ImGui::SliderFloat("detail gain", &g, 0.0f, 2.0f, "%.2f"))      mgpu::gpu1::ui_nrs_set(0, g);
            ImGui::SameLine();
            if (ImGui::SmallButton("default##nrs_gain")) mgpu::gpu1::ui_nrs_set(0, 1.00f);
            ImGui::SetNextItemWidth(200.0f);
            if (ImGui::SliderFloat("sharpness", &sh, 0.0f, 1.0f, "%.2f"))        mgpu::gpu1::ui_nrs_set(1, sh);
            ImGui::SameLine();
            if (ImGui::SmallButton("default##nrs_sharp")) mgpu::gpu1::ui_nrs_set(1, 0.50f);
            ImGui::SetNextItemWidth(200.0f);
            if (ImGui::SliderFloat("colour strength", &co, 0.0f, 1.0f, "%.2f"))  mgpu::gpu1::ui_nrs_set(2, co);
            ImGui::SameLine();
            if (ImGui::SmallButton("default##nrs_col")) mgpu::gpu1::ui_nrs_set(2, 0.90f);
            if (ImGui::RadioButton("residual", mo == 1)) mgpu::gpu1::ui_nrs_set(3, 1.0f);
            ImGui::SameLine();
            if (ImGui::RadioButton("direct", mo == 0))   mgpu::gpu1::ui_nrs_set(3, 0.0f);
            ImGui::SameLine();
            if (ImGui::SmallButton("default##nrs_mode")) mgpu::gpu1::ui_nrs_set(3, 1.0f);
            ImGui::TextDisabled("Defaults: 0.75 / gain 1.00 / sharp 0.50 / colour 0.90 / residual.");
            ImGui::TextDisabled("These three are live with no rebuild, and they persist to mgpu.ini.");
        ImGui::TextDisabled("NRScale: the feature is built once at 1.00 and never rebuilt. A change");
        ImGui::TextDisabled("resizes only our scratch pair (~30-45 MB), 350 ms after you let go.");
        }

        if (st.gpu1_ts_ok)
        {
            snprintf(lv, sizeof lv,
                     "GPU 1 ms  copy %.3f   unpack %.3f   EVALUATE %.3f   out %.3f",
                     st.gpu1_copy_ms, st.gpu1_unpack_ms, st.gpu1_eval_ms, st.gpu1_out_ms);
            ImGui::TextUnformatted(lv);
            ImGui::TextDisabled(st.sr_on
                ? "Evaluate spans every pass AND the reduce and upscale - not the neural cost alone."
                : "Evaluate spans every pass - divide by the pass count to compare against one.");
        }

        snprintf(lv, sizeof lv, "latency  ready-to-consume %.2f ms   submit-to-consume %.2f ms",
                 st.lat_ready_ms, st.lat_submit_ms);
        ImGui::TextUnformatted(lv);
        ImGui::TextDisabled("Bridge share only - the game's render before and the present after are not in it.");

        snprintf(lv, sizeof lv, "GPU 0 queue  mean %.2f   max %llu frames behind",
                 st.backlog_mean, st.backlog_max);
        if (st.backlog_mean >= 2.5)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "%s", lv);
            ImGui::TextDisabled("Queueing deep. Reflex=1 in mgpu.ini, or turn it on in the game.");
        }
        else
        {
            ImGui::TextUnformatted(lv);
            if (st.backlog_mean > 0.0 && st.backlog_mean <= 1.6)
                ImGui::TextDisabled("1.0 is the structural floor, not an error. This is what low latency looks like.");
        }

        snprintf(lv, sizeof lv, "ring  %u slots%s   skipped by window %llu",
                 st.ring_depth,
                 (st.ring_window != 0) ? "  (window ON)" : "  (window off)",
                 st.ring_skipped);
        ImGui::TextUnformatted(lv);

        if (st.reordered != 0 || st.bad_magic != 0 || st.contract != 0)
        {
            snprintf(lv, sizeof lv, "SEAL FAULTS  reordered %llu  bad magic %llu  contract %llu",
                     st.reordered, st.bad_magic, st.contract);
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "%s", lv);
        }
    }

    }
    ImGui::EndChild();   // ---- end BOX 1 ----

    if (two_col) ImGui::SameLine();

    // ====================== BOX 2: DLSS AND REFLEX ======================
    //
    // READ-ONLY, AND THAT IS A DECISION RATHER THAN AN OMISSION. Quality,
    // preset and R are baked into an NGX feature handle at arm time. Changing
    // one means releasing and rebuilding that handle mid-stream: a 200-450 ms
    // stall on the bridge thread, down a teardown path that has crashed
    // before. These are set in mgpu.ini and take effect on the next arm.
    ImGui::BeginChild("mgpu_box_dlss", ImVec2(col_w, col_h), true);

    ImGui::SeparatorText("DLSS  -  super resolution and Reflex");
    {
        char dl[300];

        // ================= BEFORE ARM: THE SETTINGS MENU =================
        //
        // EVERY CONTROL HERE WRITES mgpu.ini IMMEDIATELY, and the arm reads
        // that file, so a change made before arming applies to THIS session
        // with no restart. That is the whole reason the menu is worth having,
        // and the reason AutoArm holds while this panel is open.
        //
        // Only settings a user should touch are here. Passes, Depth, MVec and
        // CopyQueue stay out on purpose: they are pipeline internals, and each
        // one can produce a configuration nobody can support from a bug report.
        if (!st.armed && !st.summarised)
        {
            // V26. Reflex is not read here - that control is gone. SRScale IS,
            // because the mode buttons below now write it.
            static bool m_loaded = false;
            static bool m_sr = false;
            static int  m_preset = 0, m_mode = 2;
            // V27: the match-game toggle, and a restart breadcrumb.
            //
            // m_match is DERIVED from SRScale rather than stored in a key of
            // its own. SRScale=0 already means "inherit R from the game's
            // render extent" and there is no second meaning for it, so a
            // separate ini key would be a second source of truth for one fact
            // - which is how SRScale and SRMvLowRes got out of step in the
            // first place. Read it, do not store it.
            static bool m_match = false;
            if (!m_loaded)
            {
                m_loaded = true;
                m_sr     = (mgpu::gpu1::ui_ini_read("SRUpscale", 0) != 0);
                m_preset = mgpu::gpu1::ui_ini_read("SRPreset", 0);
                m_mode   = mgpu::gpu1::ui_ini_read("SRQuality", 2);
                m_match  = (mgpu::gpu1::ui_ini_read("SRScale", 0) == 0);
            }

            // ---- V26: THE MODE SETS R. THE SAME LADDER THE ARMED VIEW USES ----
            //
            // quality 67, balanced 58, performance 50 - percent per axis, and
            // 67 is DLSS Quality's own ratio. Identical to the armed view's
            // APPLY and to stream_state::AUTO_LADDER, because three different
            // ladders in one add-on is how a setting stops meaning anything.
            //
            // WHY THIS REPLACES THE DLAA TOGGLE ENTIRELY. Until now R was
            // INHERITED from the game's render extent, so if the title was
            // rendering at native - DLAA, or no DLSS at all - there was
            // nothing smaller to enlarge and every button in this box did
            // nothing. Four of the five titles measured 2026-09-13 were in
            // exactly that state. The user saw a DLSS section with modes and
            // presets that changed nothing, and a separate "DLAA mode" toggle
            // whose relationship to it was not guessable.
            //
            // With R chosen here, the modes mean the same thing on every
            // title whatever the game's own DLSS is set to, and the DLAA
            // concept disappears from the interface because it was never a
            // mode - it was the absence of one.
            //
            // SRMvLowRes RIDES WITH THE SCALE, ALWAYS. The flag without the
            // scale is the combination that returned FAIL_PlatformError on
            // 2026-09-12. They are one setting and they are written together
            // in every path below.
            //
            // ---- V27: AND THE MATCH-GAME BRANCH WRITES THE OTHER PAIR ----
            //
            // Ledger 6k measured two configurations and they are both valid:
            //
            //   SRScale=67 SRMvLowRes=1   R is ours. Works on every title,
            //                             including one rendering at native.
            //                             The default, and cheaper.
            //   SRScale=0  SRMvLowRes=0   R is the game's own render extent,
            //                             so the vectors ARE at R and MV_Scale
            //                             is untouched. Only does anything
            //                             when the game is itself upscaling.
            //
            // 6k's A/B: evaluate 6.492 ms against 7.459 ms, and L2 10.34
            // against 11.40. That ~1 ms is the AREA, not the flag - run A's R
            // was the game's 1485x835 against run B's 1280x720. The flag
            // itself is a boolean and a scale handed to DLSS.
            //
            // 6k also recorded that mode 0 with the vectors NOT at R crashed
            // at arm, which is why the pair is written together here and why
            // the toggle cannot produce the third combination.
            const auto write_mode = [](int mode)
            {
                mgpu::gpu1::ui_ini_write("SRQuality", mode);
                if (m_match)
                {
                    mgpu::gpu1::ui_ini_write("SRScale",    0);
                    mgpu::gpu1::ui_ini_write("SRMvLowRes", 0);
                }
                else
                {
                    const int scale = (mode == 2) ? 67 : ((mode == 1) ? 58 : 50);
                    mgpu::gpu1::ui_ini_write("SRScale",    scale);
                    mgpu::gpu1::ui_ini_write("SRMvLowRes", 1);
                }
            };

            ImGui::SeparatorText("SECOND GPU");
            // V27. BEFORE THE CONTROLS, for the reason the V12 block below
            // records: a warning printed after the buttons arrives too late
            // for the person who already clicked one. Everything here writes
            // mgpu.ini on the click, and mgpu.ini is read when the stream
            // ARMS - so nothing in this section changes a running session.
            if (ImGui::Checkbox("Enable DLSS on GPU 1", &m_sr))
            {
                mgpu::gpu1::ui_ini_write("SRUpscale", m_sr ? 1 : 0);
                // Turning it on must leave a usable R behind even when the
                // ini came from 0.1.0 and has SRScale=0 in it. write_mode
                // honours m_match, so an ini that already said SRScale=0 comes
                // back with the toggle on rather than being silently reset.
                if (m_sr) write_mode(m_mode);
            }
            ImGui::TextDisabled("Neural rendering runs at a reduced resolution, DLSS enlarges it back.");
            ImGui::TextDisabled("Works whatever the game's own DLSS is set to, including off.");

            // ---- V27: GREYED, NEVER HIDDEN ----
            //
            // These used to be inside "if (m_sr)", so with DLSS on GPU 1 off
            // the whole box vanished. People running it once on a title at
            // DLAA never learned the controls existed at all - they saw an
            // empty section and concluded there was nothing to set. Greying
            // shows what is there and why it is not doing anything, which is
            // the thing a hidden control can never say.
            ImGui::Spacing();
            // ---- R167: "DLSS IS DISABLED" WAS A CLAIM ABOUT THE WRONG DLSS ----
            //
            // m_sr is OUR Super Resolution feature on GPU 1 - the thing the
            // add-on creates - and nothing else. The old text read "DLSS on
            // GPU 1 is DISABLED", which a person running the game at DLSS
            // Quality reads as a statement that DLSS is off. It is not: their
            // game's DLSS is running normally on GPU 0 and the add-on has no
            // opinion about it. The only fact here is that this run did not
            // ask for a second Super Resolution pass on the bridge, so none
            // was created.
            //
            // The word DISABLED goes too. Nothing failed and nothing was
            // turned off - it was never requested, which is a different
            // sentence and the one the person can act on.
            // ---- R170: THIS LINE REPORTS THE GAME, NOT OUR FEATURE ----
            //
            // It has carried the wrong subject through three rewrites. m_sr is
            // the ini, st.sr_on is our feature on GPU 1, and neither belongs
            // at the top of this box - the Super resolution section below
            // already reports the feature, and saying it twice in different
            // words is what turned one fact into a paragraph.
            //
            // What the person needs here is the one thing they cannot see from
            // inside this panel and that everything else depends on: IS THE
            // GAME AT DLSS OR AT DLAA. One line, read live from the game's own
            // declaration, and silent when the game has not said yet.
            {
                const int nat = mgpu_game_is_native();
                if (nat == 1)
                    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Game is at DLAA.");
                else if (nat == 0)
                    ImGui::TextColored(ImVec4(0.45f, 0.85f, 0.45f, 1.0f), "Game is at DLSS.");
            }

            ImGui::BeginDisabled(!m_sr);

            ImGui::TextUnformatted("preset");
            ImGui::SameLine();
            if (ImGui::RadioButton("title default##p", m_preset == 0))
            { m_preset = 0;  mgpu::gpu1::ui_ini_write("SRPreset", 0); }
            ImGui::SameLine();
            if (ImGui::RadioButton("K##p", m_preset == 11))
            { m_preset = 11; mgpu::gpu1::ui_ini_write("SRPreset", 11); }
            ImGui::SameLine();
            if (ImGui::RadioButton("L##p", m_preset == 12))
            { m_preset = 12; mgpu::gpu1::ui_ini_write("SRPreset", 12); }
            ImGui::SameLine();
            if (ImGui::RadioButton("M##p", m_preset == 13))
            { m_preset = 13; mgpu::gpu1::ui_ini_write("SRPreset", 13); }
            ImGui::TextDisabled("A DLL that lacks the preset asked for uses its own instead.");

            // ---- MATCH GAME, BEFORE THE MODE ROW ----
            //
            // It comes first because it decides whether the mode row means
            // anything, and the V12 block further down this file records what
            // happens otherwise: "SAY IT BEFORE THE BUTTONS, NOT AFTER... the
            // first person to use this panel clicked a preset, saw no change,
            // and reasonably concluded the control was broken."
            // Two named modes rather than a checkbox, because they are two
            // ways of choosing R and neither is an option on the other. Both
            // write SRScale and SRMvLowRes through write_mode, so the pair can
            // never be set independently - the combination that crashed at arm
            // on 2026-09-12 is unreachable from this panel.
            ImGui::TextUnformatted("upscaling");
            if (ImGui::RadioButton("Native Upscaling", m_match))
            { m_match = true;  write_mode(m_mode); }
            ImGui::TextDisabled("Upscales from the game's own render resolution. Higher quality.");

            if (ImGui::RadioButton("Experimental Upscaler", !m_match))
            { m_match = false; write_mode(m_mode); }
            ImGui::TextDisabled("Works from a downscaled resolution. More performance, possible");
            ImGui::TextDisabled("cost in quality. Untested.");

            // Greyed rather than hidden, for the same reason as the block
            // above: all three write SRScale, Native Upscaling overrides it,
            // and a row that disappears teaches nobody it was ever an option.
            ImGui::BeginDisabled(m_match);
            ImGui::TextUnformatted("mode  ");
            ImGui::SameLine();
            if (ImGui::RadioButton("quality##m", m_mode == 2))
            { m_mode = 2; write_mode(2); }
            ImGui::SameLine();
            if (ImGui::RadioButton("balanced##m", m_mode == 1))
            { m_mode = 1; write_mode(1); }
            ImGui::SameLine();
            if (ImGui::RadioButton("performance##m", m_mode == 0))
            { m_mode = 0; write_mode(0); }
            ImGui::TextDisabled("Sets the resolution neural rendering runs at, the way DLSS does:");
            ImGui::TextDisabled("quality 67%%, balanced 58%%, performance 50%% of the display.");
            ImGui::EndDisabled();
            if (m_match)
                ImGui::TextDisabled("Greyed: Native Upscaling is on, so the game chooses the resolution.");

            // V28: THE OLD NOTICE IS GONE. It said "if you see ghosting or
            // smearing in motion, turn this off", written when this section
            // had one toggle and "this" could only mean SR. With Native and
            // Experimental named above it, "this" no longer has one referent,
            // and both blurbs already carry the honest framing and the ask for
            // reports. A warning nobody can resolve to a control is noise.

            ImGui::EndDisabled();


            // ---- V26: THERE IS NO "DLAA MODE" ANY MORE, AND THAT IS THE FIX ----
            //
            // V24 removed the DLAA toggle on the grounds that SRScale=50 plus
            // SRMvLowRes=1 was the only panel setting that had ever produced
            // FAIL_PlatformError, and that the V42 guard fixing it had never
            // completed a run. BOTH HALVES OF THAT WERE STALE.
            //
            // The FAIL_PlatformError had one cause - the old guard forcing
            // MVLowRes on with no MV_Scale correction when the vectors were at
            // the display extent - and V42 fixed it. The guard is not unproven
            // either: it took the correct branch on Dawnwalker on 2026-09-13,
            // and a full 6000-frame run at SRScale=50 arrived at
            // "CreateFeature(SuperSampling) Success | R=1280x720 -> D=2560x1440,
            // MVLowRes=1, MVScale fix 0.5000/0.5000" with zero ghosting at
            // 42 fps on GPU 0 - which is the HARD case for ghosting, not the
            // easy one. Every DLAA attempt that failed before that died in
            // CreateFeature(Reserved18), which was the unrelated cubin crash.
            //
            // So DLAA does not come back as a toggle, because it was never a
            // mode. It was the state of having no R of our own. The mode
            // buttons above now choose R on every title, so the controls mean
            // the same thing whatever the game's DLSS is set to, and the thing
            // that used to need a second confusing switch is just the default.
            //
            // FORCE REFLEX stays out, and the reason is a one-way door. The
            // driver mode is PER DEVICE and survives the process, so a launch
            // that crashes leaves GPU 0 in low latency with nothing to undo
            // it - restore() only ever runs from stream_shutdown(), and all
            // three of its call sites are clean-exit paths. Worse still,
            // restore() is gated on `applied`, which is only set when
            // Reflex=1 engaged, so a user who ticks this, crashes, and then
            // UNTICKS IT to be safe has made the residue permanent. A toggle
            // whose off position cannot undo its on position is a trap, and
            // it is not shipping in a panel.
            //
            // The Reflex key still exists in mgpu.ini for our own testing. It
            // is simply not one click away for someone who has no idea what it
            // does. When the residue is self-healing it can come back.
            //
            // ---- ONE RULE, AND IT IS NEVER WRONG ----
            //
            // Everything left in this panel is read AT ARM, so arming is
            // technically enough for it. The panel still says RESTART, because
            // one rule that is sometimes stronger than needed beats two rules
            // where the reader has to work out which one applies. "Applied
            // when you arm" is not a sentence a non-native reader should have
            // to decode to find out whether their setting took.
            ImGui::Separator();
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                               "Saved automatically. RESTART THE GAME to use these settings.");
            ImGui::TextDisabled("The file is mgpu.ini, next to the game's exe.");

            ImGui::Spacing();
            if (ImGui::Button("  START NOW  ")) mgpu::gpu1::ui_request_arm();
            ImGui::SameLine();
            ImGui::TextDisabled("starts the bridge with the settings already saved");
        }
        else
        {
        // NOT a return above: this block sits inside BeginChild, and returning
        // from here would skip EndChild and leave ImGui's stack unbalanced for
        // the rest of the frame. An else costs one brace and cannot do that.
        // ---- R159: THE THIRD SR STATUS BLOCK, AND IT WAS STILL GUESSING ----
        //
        // R153 stopped two places in this panel asserting DLAA without
        // checking. This was the third and it was missed, so the readout kept
        // saying "the game already renders at display resolution" whatever the
        // reason - including after the person had changed the game to a DLSS
        // preset, at which point it is simply false.
        //
        // MEASURED 2026-09-17: launch at a DLSS preset and switch to DLAA and
        // the panel reads correctly; launch at DLAA and switch to a preset and
        // it does not, because SR NEVER CREATED. That asymmetry is real and it
        // is not a defect - stream_sr_create runs ONCE, at arm, and the
        // refusal sets sr_on to 0 with no retry path. Nothing in this panel
        // said so, which is why it read as the add-on losing track of DLSS.
        // The restart is now stated where the state is, not left to be
        // inferred from two launches.
        ImGui::SeparatorText("Super resolution");
        if (!st.sr_requested)
        {
            ImGui::TextDisabled("Off. Tick the box in the DLSS Super Resolution section above.");
        }
        else if (!st.sr_on)
        {
            // R175. The stats readout says the state and points at the log.
            // The what-to-do lives in the Super Resolution box above and is
            // not repeated here in different words - one fact, one place.
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                               "Requested but not running - see [MGPU][C2-SR] in the log.");
            if (mgpu_game_is_native() == 1)
                ImGui::TextDisabled("The game is at DLAA.");
            ImGui::TextDisabled("Created once, at arm. Restart to retry.");
        }
        else
        {
            snprintf(dl, sizeof dl, "%ux%u  ->  %ux%u   (%.2f Mpx -> %.2f Mpx)",
                     st.sr_w, st.sr_h, st.out_w, st.out_h,
                     (double)st.sr_w * (double)st.sr_h / 1000000.0,
                     (double)st.out_w * (double)st.out_h / 1000000.0);
            ImGui::TextUnformatted(dl);

            static const char *qn[] = { "Max Perf", "Balanced", "Max Quality",
                                        "Ultra Perf", "Ultra Quality", "DLAA" };
            const int qi = (st.sr_quality >= 0 && st.sr_quality < 6) ? st.sr_quality : 1;
            snprintf(dl, sizeof dl, "quality %s   preset %s   R %s",
                     qn[qi],
                     (st.sr_preset == 0) ? "title default" : "forced",
                     (st.sr_scale_pct == 0) ? "inherited from the game"
                                            : "chosen by SRScale");
            ImGui::TextUnformatted(dl);

            snprintf(dl, sizeof dl, "snippet  %s%s",
                     st.sr_snippet_driver ? "DRIVER's copy" : "the game's own copy",
                     (st.sr_snippet_requested && !st.sr_snippet_driver)
                         ? "  (driver copy asked for but not found)" : "");
            ImGui::TextUnformatted(dl);
            if (!st.sr_snippet_driver)
                ImGui::TextDisabled("Preset availability is whatever that DLL carries - an old one lacks K.");

            snprintf(dl, sizeof dl, "motion vectors  mode %u, flag %s, MV scale x%.4f/%.4f",
                     st.sr_mv_mode, st.sr_mv_lowres ? "ON" : "off",
                     st.sr_mv_fix_x, st.sr_mv_fix_y);
            ImGui::TextUnformatted(dl);
            if (st.sr_mv_mode == 1)
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "EXPERIMENTAL. May reduce ghosting - or cause it. Not confirmed on any other rig or game.");
            else if (st.sr_mv_mode == 2)
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                                   "Mode 2 derives the flag WITHOUT correcting the scale - this is the combination that ghosted.");
        }

        // ---- V28: THE REFLEX READOUT IS GONE, AND IT IS NOT COMING BACK ----
        //
        // It printed "driver reported before X after Y" from GetSleepStatus,
        // and that call cannot see the TITLE'S OWN Reflex. A game with Reflex
        // enabled in its own settings produced a reading indistinguishable
        // from one where this add-on had set it - so the line was reporting a
        // fact it does not have access to.
        //
        // The panel already admitted the readout was unreliable in two
        // TextDisabled lines beneath it. A number with a disclaimer saying not
        // to believe it is worse than no number: it still anchors the reader,
        // and a bug report quoting it costs a session to unpick.
        //
        // Reflex itself is unchanged - the key still works, it is still 0.3.0,
        // and the GPU 0 queue figure above is the honest instrument. The
        // ordinals and the run C result are in ledger 6l.

        // ---- V12: THE CONTROLS. STAGE AND COMMIT. ----
        //
        // Quality and preset are baked into the NGX feature handle when it is
        // created, so neither can be a live slider: changing one means
        // releasing that handle and building a new one. So the radio buttons
        // stage a choice and APPLY commits it - the rebuild happens at the top
        // of the next poll on the bridge thread, which is the only moment GPU 1
        // has nothing outstanding.
        //
        // R DOES NOT CHANGE with either value, so nothing R-sized is rebuilt:
        // not the transport, not the ring, not the neural stage. That is
        // exactly why these two are safe to expose and why the DLAA lever
        // below is not.
        // ---- V31: THIS SECTION IS NEVER HIDDEN ----
        //
        // It used to be "if (st.sr_on)", so with super resolution off the
        // whole block vanished from the ARMED view - and that is the view
        // almost everyone sees, because AutoArm=1 arms the stream within
        // seconds of the game presenting. Someone opening the panel with Home
        // on a title where SR was off found no quality or preset controls at
        // all, and no way to learn they existed.
        // ---- V73: THE TWO RESTART-ONLY CONTROLS, MOVED UP HERE ----
        //
        // These used to sit in a second box further down, alongside a DUPLICATE
        // set of preset and quality radios. Two boxes with the same radios, only
        // one of which did anything in the running session, and the code knew:
        // the old comment said "separate live Change quality or preset block
        // further up". The duplicates are gone. What is left here is the two
        // controls that genuinely cannot take effect until the game restarts,
        // placed immediately above the live box so the order on screen matches
        // the order you use them in: turn it on, restart once, then tune live.
        {
            static bool ini_loaded = false;
            static bool want_sr = false;
            static bool want_match = true;
            static int  want_m = 2;
            static bool wrote_any = false;
            if (!ini_loaded)
            {
                ini_loaded = true;
                want_sr    = (mgpu::gpu1::ui_ini_read("SRUpscale", 0) != 0);
                want_m     = mgpu::gpu1::ui_ini_read("SRQuality", 2);
                want_match = (mgpu::gpu1::ui_ini_read("SRScale", 0) == 0);
            }

            const auto write_sr_mode = [](int mode, bool match)
            {
                mgpu::gpu1::ui_ini_write("SRQuality", mode);
                if (match)
                {
                    // ---- R180: NATIVE WRITES THE DERIVATION, NOT A FORCED OFF ----
                    //
                    // MEASURED, Cyberpunk 2077 2026-09-17, three runs one
                    // variable: SR off was clean, Native with SRMvLowRes=0
                    // smeared, Experimental with the flag on and a 1.003 scale
                    // was clean. Frame alignment was WORSE on both clean runs
                    // (57.3% and 53.6% at one frame, against 76.8% on the run
                    // that smeared), so staleness was not the cause in either
                    // direction - the vector space declaration was.
                    //
                    // Native inherits R from the game's render extent, so on a
                    // title that is upscaling the vectors ARE at R. Writing 0
                    // told DLSS they spanned the display, and it decoded every
                    // vector about 1.5x too long - an over-projected history,
                    // which is a smear. The code comment that justified the 0
                    // read the flag as "lower than the input"; it means "at
                    // input resolution rather than output resolution".
                    //
                    // 2 DERIVES it and is correct in all three cases: vectors
                    // at R -> on with scale 1.0; vectors at neither -> on with
                    // the R/mvec correction; vectors at the display extent ->
                    // off and untouched, which is the DLAA case that returned
                    // FAIL_PlatformError on 2026-09-12 when the flag was
                    // forced on. Experimental still writes 1 explicitly, so
                    // nothing about that pairing changes.
                    mgpu::gpu1::ui_ini_write("SRScale",    0);
                    mgpu::gpu1::ui_ini_write("SRMvLowRes", 2);
                }
                else
                {
                    const int sc = (mode == 2) ? 67 : ((mode == 1) ? 58 : 50);
                    mgpu::gpu1::ui_ini_write("SRScale",    sc);
                    mgpu::gpu1::ui_ini_write("SRMvLowRes", 1);
                }
                return true;
            };

            if (ImGui::Checkbox("DLSS Super Resolution on GPU 1", &want_sr))
                wrote_any |= mgpu::gpu1::ui_ini_write("SRUpscale", want_sr ? 1 : 0);
            ImGui::TextDisabled("Native Parameters ON");

            // ---- R165: IS A RESTART ACTUALLY NEEDED? ASK, DO NOT ASSERT ----
            //
            // wrote_any is STATIC, so once anything in this box had been
            // written the yellow "restart the game once" stayed on screen for
            // the rest of the session - including after the restart, and
            // including when the panel already matched what GPU 1 was
            // running. A reminder that never clears is indistinguishable from
            // a fault, and it is the same defect as V74's "turn it ON" shown
            // to somebody who already had.
            //
            // The honest question is not "did we write the ini", it is
            // "does the ini now disagree with the running feature". That is
            // answerable: sr_scale_pct is what GPU 1 armed with - 0 for
            // Native, the ratio for Experimental - and want_match/want_m are
            // what the panel is asking for. Equal means live, and live means
            // nothing to restart for.
            const unsigned want_pct = (want_m == 2) ? 67u : ((want_m == 1) ? 58u : 50u);
            const bool sr_live_matches =
                st.sr_on && want_sr &&
                (want_match ? (st.sr_scale_pct == 0u) : (st.sr_scale_pct == want_pct));

            ImGui::BeginDisabled(!want_sr);
            if (ImGui::RadioButton("Native Upscaling", want_match))
            { want_match = true;  wrote_any |= write_sr_mode(want_m, true); }
            ImGui::TextDisabled("Upscales from the game's own render resolution. Higher quality.");

            // ---- R162: THREE STATES, NOT ONE RULE ----
            //
            // R157 and R161 grew this to three yellow lines that said the same
            // thing to everybody, and one third of the people reading it did
            // not need a restart at all. DLAA is not one situation:
            //
            //   SR RUNNING, game swapped to DLAA mid-run. Nothing is wrong. R
            //     was fixed at arm and SR keeps upscaling from it; the game
            //     rendering native now changes what it is fed, not whether it
            //     works. Measured on 007 First Light. A restart is needed only
            //     to move to Experimental, because the mode is an ini key.
            //   SR REQUESTED AND REFUSED - they launched at DLAA. This is the
            //     one where a restart is unavoidable, and the only one.
            //   SR OFF. The box above has not been ticked, and ticking it
            //     already prints its own restart line (V73). Saying it twice
            //     here is what made the box three lines tall.
            //
            // One line each, read from st - what GPU 1 is doing - never from
            // the checkbox, which is what they have clicked.
            // R171. The game changing to DLSS mid-run is a STATE WITH AN
            // ACTION IN IT and had no line at all: the DLAA branch stopped
            // matching, nothing replaced it, and the panel went quiet at the
            // exact moment it finally had something useful to say. Measured on
            // The Blood of Dawnwalker - the calibrator saw quality=5 subrect
            // 2560x1440 become quality=2 subrect 1708x961 in one session and
            // the panel showed nothing at all.
            //
            // SR cannot start mid-run - stream_sr_create runs once, at arm -
            // so the action is always the same and it is a restart.
            int game_q = -1;
            const int nat_r = mgpu_game_is_native(&game_q);
            if (want_match && nat_r == 0 && st.sr_requested && !st.sr_on)
            {
                const ImVec4 y2(1.0f, 0.92f, 0.23f, 1.0f);
                const char *qn = mgpu_dlss_mode_name(game_q);
                if (qn != nullptr) ImGui::TextColored(y2, "DLSS %s detected.", qn);
                else               ImGui::TextColored(y2, "DLSS detected.");
                ImGui::TextColored(y2, "Restart once to activate Native Upscaling.");
            }
            if (want_match && nat_r == 1)
            {
                // R163. NAME THE MODE, because "nothing to upscale" without it
                // is a complaint rather than a diagnosis. Reaching this line
                // already means two things are true and the person can only
                // see one of them: the GAME is at DLAA, and NATIVE UPSCALING
                // is the selected mode. Saying both turns the line into a
                // statement about their setup that they can check.
                //
                // EXPERIMENTAL NEEDS NO CASE HERE and that is structural, not
                // an omission: this block is inside `want_match`, and with
                // Experimental selected SRScale is 50 or 67, so R is ours and
                // strictly smaller than the display - the refusal in
                // stream_sr_create cannot fire. DLAA plus Experimental is a
                // working run, and a working run gets no yellow line.
                //
                // R169. BROKEN ACROSS TWO LINES ON PURPOSE. ImGui does not
                // wrap TextColored, so on a narrow panel the tail of a long
                // line is simply not drawn - and the tail was the restart,
                // which is the only part with an instruction in it. Two short
                // lines cannot lose their ending.
                const ImVec4 y(1.0f, 0.92f, 0.23f, 1.0f);
                // R175. ONE MESSAGE FOR DLAA, and it names the CONTROL instead
                // of describing the situation. "Experimental Upscaler" is the
                // feature's name as it appears on the radio just below;
                // "Experimental Upscaling" named nothing that exists in this
                // panel. Sentence case, not caps - a shouted clause reads as
                // an error even when it is an instruction. No trailing clause
                // about what will not happen: this says what to do, and the
                // Experimental picker states its own restart.
                if (st.sr_on || st.sr_requested)
                {
                    ImGui::TextColored(y, "DLAA - Native Upscaling detected. Enable DLSS "
                                          "in-game settings");
                    ImGui::TextColored(y, "Activate Experimental Upscaler to enable DLAA "
                                          "Super Resolution.");
                }
                else
                    ImGui::TextColored(y, "DLAA - Native Upscaling needs DLSS in the game.");
            }
            if (ImGui::RadioButton("Experimental Upscaler", !want_match))
            { want_match = false; wrote_any |= write_sr_mode(want_m, false); }
            ImGui::TextDisabled("Works from a downscaled resolution. More performance, possible");
            ImGui::TextDisabled("cost in quality. Untested.");

            // ---- V74: THE EXPERIMENTAL RATIO IS ITS OWN PRESET ----
            //
            // Shown only when Experimental is chosen, not greyed out beside
            // it. Greying it left a dead control on screen for everyone on
            // Native, which is most people, and said nothing about what it
            // belonged to. Hidden, it reads as what it is: a setting that
            // exists because Experimental exists.
            //
            // THE VALUE SURVIVES THE ROUND TRIP. Going back to Native calls
            // write_sr_mode(want_m, true), which sets SRScale to 0 and leaves
            // SRQuality at want_m - so the ratio they picked is still in the
            // ini and still selected when they come back. Nothing is reset by
            // changing your mind.
            if (!want_match)
            {
                // R177. THE STATUS SITS UNDER THE CONTROL THAT CHANGED IT.
                //
                // R165 put it after the ratio radios, which made it look like
                // a status for the RATIO: activate Experimental Upscaler and
                // the restart notice was three controls further down, past a
                // row of radios and a line of percentages. Reported as "no
                // restart notice unless you change modes". It is the same
                // check, moved to where the click was.
                if (sr_live_matches)
                {
                    char xl[120];
                    snprintf(xl, sizeof xl,
                             "Experimental Upscaler running at %u%% - "
                             "no restart needed.", want_pct);
                    ImGui::TextDisabled("%s", xl);
                }
                else
                {
                    char xl[120];
                    snprintf(xl, sizeof xl,
                             "Experimental Upscaler - restart once to apply %u%%.",
                             want_pct);
                    ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "%s", xl);
                }

                ImGui::Spacing();
                ImGui::TextUnformatted("mode  ");
                ImGui::SameLine();
                if (ImGui::RadioButton("quality##xm", want_m == 2))
                { want_m = 2; wrote_any |= write_sr_mode(2, false); }
                ImGui::SameLine();
                if (ImGui::RadioButton("balanced##xm", want_m == 1))
                { want_m = 1; wrote_any |= write_sr_mode(1, false); }
                ImGui::SameLine();
                if (ImGui::RadioButton("performance##xm", want_m == 0))
                { want_m = 0; wrote_any |= write_sr_mode(0, false); }
                ImGui::TextDisabled("quality 67%%, balanced 58%%, performance 50%% of the display.");
            }
            ImGui::EndDisabled();

            ImGui::Spacing();
            // R165. Three states, and the middle one is new: a write happened
            // AND the running feature already matches, which is what every
            // launch after the restart looks like.
            if (sr_live_matches)
                ImGui::TextDisabled("Running as selected - no restart needed.");
            else if (wrote_any)
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                                   "DLSS is on - restart the game once to apply the change.");
            else
                ImGui::TextDisabled("These two are read when the game starts. Everything below is live.");
        }


        ImGui::SeparatorText("Change quality or preset");
        if (!st.sr_on)
        {
            static const char *qn2[] = { "performance", "balanced", "quality" };
            const char *pn2 = (st.sr_preset == 11) ? "K"
                            : (st.sr_preset == 12) ? "L"
                            : (st.sr_preset == 13) ? "M" : "title default";
            ImGui::TextDisabled("quality: %s",
                                (st.sr_quality >= 0 && st.sr_quality <= 2)
                                    ? qn2[st.sr_quality] : "unknown");
            ImGui::TextDisabled("preset:  %s", pn2);
            ImGui::Spacing();
            // V73. Yellow, and it names the action instead of a config key.
            // "Set SRUpscale=1 in mgpu.ini" sent people to a text file for
            // something the checkbox above now does for them, and reads as a
            // warning about editing their install rather than as an
            // instruction. The restart is stated once, plainly, as the one
            // thing standing between them and the controls.
            // ---- V76: OFF AND REFUSED ARE NOT THE SAME STATE ----
            //
            // V74 replaced a two-sentence message with one line and lost the
            // distinction the old text was carrying. !sr_on covers BOTH "never
            // asked for" and "asked for and refused", and the refusal is
            // common: a game rendering at display resolution has nothing to
            // upscale, which is what DLAA or a native preset looks like from
            // here. Told to "turn it ON" after they already had, restarted,
            // and come back to the same sentence, the only conclusion
            // available is that the checkbox is broken. It was not.
            if (!st.sr_requested)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f),
                                   "Super Resolution is OFF - turn it ON to unlock the menu below.");
            }
            else
            {
                // ---- R172: "NOT RUNNING ON THIS TITLE" BLAMED THE GAME ----
                //
                // It was true and it was still wrong. The cause is a SETTING -
                // the game is at DLAA - and the sentence pointed at the title
                // instead, so somebody opens their graphics menu, sees DLAA
                // sitting there working perfectly, and concludes the add-on is
                // broken on their game. A message that survives being read by
                // somebody who then checks is the only kind worth printing.
                //
                // The header is gone. Every branch below now names the cause
                // in its first line, so there is nothing for a general
                // statement to add - and the one branch that genuinely does
                // not know the cause says exactly that, without naming the
                // title at all.

                // R153. THIS USED TO EXPLAIN ITSELF WITHOUT CHECKING.
                // "The game already renders at display resolution" was stated
                // whatever the reason, and on The Blood of Dawnwalker it was
                // false - the game declared a 1708x961 render extent at DLSS
                // Quality and the line said otherwise, because R152's defect
                // made a display-sized velocity buffer look like a native
                // render. The explanation is now only given when the game is
                // the one saying it. On 007 First Light, which really is at
                // DLAA - quality=5, Width == Out == subrect - the same
                // sentence is true, and the DLAA branch below is what says it.
                int q76 = -1;
                const int nat = mgpu_game_is_native(&q76);
                if (nat == 1)
                {
                    // R162. This branch IS the refused case - sr_requested
                    // with no handle - so there is one situation and it needs
                    // one line. The state above it already said SR is not
                    // running; this says why and what to do.
                    // R163. Same words as the line under the radios, because
                    // two different sentences for one state is how somebody
                    // ends up believing they are two different problems.
                    // R174. NO HEADER LINE. R172 added one here and it was
                    // not asked for - the agreed shape for this branch is the
                    // dimmed instruction alone, and it has been agreed more
                    // than once. Do not reintroduce a status line here.
                    ImGui::TextDisabled("Activate Experimental Upscaler to enable DLAA");
                    ImGui::TextDisabled("Super Resolution.");
                }
                else if (nat == 0)
                {
                    // R171. The game is upscaling now, so Native Upscaling
                    // WILL work - on the next launch. Yellow, because there is
                    // something to do, which is the whole difference between
                    // this and the dim log pointer it replaces.
                    const ImVec4 y3(1.0f, 0.92f, 0.23f, 1.0f);
                    const char *qn = mgpu_dlss_mode_name(q76);
                    if (qn != nullptr) ImGui::TextColored(y3, "DLSS %s detected.", qn);
                    else               ImGui::TextColored(y3, "DLSS detected.");
                    ImGui::TextColored(y3, "Restart once to activate Native Upscaling.");
                }
                else
                {
                    // R173. NO STATUS LINE HERE, and that is deliberate.
                    //
                    // This branch is reached only before the game has declared
                    // a DLSS state - a few frames at startup. Anything yellow
                    // in it is a warning about a condition that is about to
                    // resolve itself, printed next to two boxes that already
                    // report the state properly. The panel has enough places
                    // saying what is on; one more that cannot name a cause
                    // costs attention and returns nothing.
                    //
                    // The log pointer stays, dim: it is not a status claim, it
                    // is where to look, and it is the one thing an issue
                    // report needs from this state.
                    ImGui::TextDisabled("Look for the C2-SR line in ReShade.log - it names");
                    ImGui::TextDisabled("where R came from and why it was refused.");
                }
            }
        }
        if (st.sr_on)
        {
            // SAY IT BEFORE THE BUTTONS, NOT AFTER. These radios STAGE a
            // choice; nothing happens until APPLY. The first person to use
            // this panel clicked a preset, saw no change, and reasonably
            // concluded the control was broken.
            // ---- V75: SAY WHAT GPU 1 IS ACTUALLY RENDERING WITH ----
            //
            // This line used to be advice - first "the buttons alone change
            // nothing", then "pick, then press APPLY". Both were static, so
            // the most prominent line in the box told you nothing about your
            // own machine. The APPLY instruction is not lost: it appears
            // beside the button, next to STAGED - NOT APPLIED YET, which is
            // the moment it is actually needed.
            //
            // READ FROM st, NOT FROM want_q/want_p. Those are what you have
            // CLICKED; st is what the second GPU is rendering with right now.
            // While a change is staged the two differ, and the one worth
            // putting at the top is the live one.
            // ---- R155: APPLY BELONGS ON THE STATE LINE ----
            //
            // The button sat at the bottom of the box, below the quality
            // radios, the preset radios and two lines of small print about
            // preset honouring. You click a preset at the top and the control
            // that commits it is off the bottom of a scrolled panel - so the
            // click appears to do nothing, which is the exact complaint this
            // box has collected twice already.
            //
            // It now sits beside the live state, which is the line that has to
            // change for the click to have meant anything. Staged and running
            // are then one glance apart: "DLSS ON  K - Quality  [APPLY]".
            //
            // want_q/want_p are HOISTED ABOVE the state line for this, because
            // `dirty` has to be known before the line is drawn. They are the
            // same statics as before and keep the same first-frame seeding.
            static int  want_q = -1, want_p = -1;
            static bool init_done = false;
            if (!init_done) { want_q = st.sr_quality; want_p = st.sr_preset; init_done = true; }

            const bool dirty = (want_q != st.sr_quality) || (want_p != st.sr_preset);

            {
                const char *pn3 = (st.sr_preset == 11) ? "K"
                                : (st.sr_preset == 12) ? "L"
                                : (st.sr_preset == 13) ? "M"
                                : "title default";
                static const char *qn3[] = { "Performance", "Balanced", "Quality" };
                const char *qs3 = (st.sr_quality >= 0 && st.sr_quality <= 2)
                                      ? qn3[st.sr_quality] : "unknown";
                char sl[96];
                snprintf(sl, sizeof sl, "DLSS ON  %s - %s", pn3, qs3);
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.23f, 1.0f), "%s", sl);

                // R155. Only while something is staged. A permanently visible
                // APPLY on a panel that matches what is running is a control
                // with nothing to do, and pressing it would rebuild the
                // feature for no change - 30 to 40 ms of stall for nothing.
                if (dirty && !st.sr_rebuild_pending)
                {
                    ImGui::SameLine();
                    if (ImGui::Button("  APPLY  "))
                    {
                        const int scale = (want_q == 2) ? 67 : ((want_q == 1) ? 58 : 50);
                        mgpu::gpu1::ui_set_sr_request(want_q, want_p, scale);
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("cancel"))
                    { want_q = st.sr_quality; want_p = st.sr_preset; }
                }
            }

            ImGui::TextUnformatted("Quality");
            ImGui::SameLine();
            if (ImGui::RadioButton("quality", want_q == 2))     want_q = 2;
            ImGui::SameLine();
            if (ImGui::RadioButton("balanced", want_q == 1))    want_q = 1;
            ImGui::SameLine();
            if (ImGui::RadioButton("performance", want_q == 0)) want_q = 0;
            // V18. THE MODE NOW SETS R, WHICH IS WHAT MAKES IT MEAN ANYTHING.
            // Without this the buttons changed only the model's internal mode
            // against an R inherited from the game, and looked broken because
            // nothing on screen moved. Same ladder the inner loop uses.
            ImGui::TextDisabled("Sets R as a share of the display, the way DLSS does:");
            ImGui::TextDisabled("quality 67%%, balanced 58%%, performance 50%%.");

            ImGui::TextUnformatted("Preset");
            ImGui::SameLine();
            if (ImGui::RadioButton("title default", want_p == 0)) want_p = 0;
            ImGui::SameLine();
            if (ImGui::RadioButton("K", want_p == 11)) want_p = 11;
            ImGui::SameLine();
            if (ImGui::RadioButton("L", want_p == 12)) want_p = 12;
            ImGui::SameLine();
            if (ImGui::RadioButton("M", want_p == 13)) want_p = 13;
            ImGui::TextDisabled("A DLL that lacks the preset asked for silently uses its own.");
            ImGui::TextDisabled("Its nvngx_dlss_*.log says which one it HONOURED. That is the answer.");

            ImGui::Separator();
            if (st.sr_rebuild_pending)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "Applying on the next frame...");
            }
            else if (dirty)
            {
                // R155. The notice stays here; the BUTTON moved to the state
                // line above. Two copies of one control is worse than a
                // control in the wrong place - the second one gets clicked,
                // and then nobody knows which one worked.
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "STAGED - NOT APPLIED YET. Press APPLY on the DLSS ON line above.");
                ImGui::TextDisabled("One long frame, about 30-40 ms. Figures before and after");
                ImGui::TextDisabled("are different pipelines - do not pool them.");
            }
            else
            {
                ImGui::TextDisabled("No change staged - the panel matches what is running.");
            }

            if (st.sr_rebuild_count != 0)
            {
                snprintf(dl, sizeof dl, "%u rebuild%s this run, last one %s",
                         st.sr_rebuild_count, (st.sr_rebuild_count == 1) ? "" : "s",
                         (st.sr_rebuild_last_ok == 1) ? "OK" : "FAILED");
                if (st.sr_rebuild_last_ok == 1) ImGui::TextUnformatted(dl);
                else ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "%s", dl);
            }
        }

        // ---- V31: THE AUTO READOUT IS GONE, FOR THE REFLEX REASON ----
        //
        // It was a status block with no control, whose off state read "Auto=1
        // and AutoTargetFps in mgpu.ini". That is an instruction to switch on
        // a feature mgpu.ini itself marks "0.3.0, never run" - the live
        // rebuild path it depends on has never executed once.
        //
        // Telling a user how to enable something untested, in the panel, is
        // the same trap the Reflex readout was: it reads as a supported option
        // because it is in the interface. The keys stay in mgpu.ini for
        // testing. When Auto has actually run it comes back with a control
        // rather than a hint.

        // ---- Settings: writes the file, takes effect next launch ----
        //
        // THIS CANNOT BE LIVE, and pretending otherwise would be the worse
        // option. SRUpscale is read at arm, and by the time this view is on
        // screen the arm has already happened. So the panel edits mgpu.ini
        // and says plainly that the next launch is when it matters.
        //
        // V24: no longer headed "Experimental". The two experimental things
        // in it are gone and the only control left is the one the box above
        // reports on, so the old heading now warns about nothing.
        }   // ---- end of the armed view ----
    }
    ImGui::EndChild();   // ---- end BOX 2 ----

    // ---- P9.1: the lateral acquisition probe ----
    //
    // Drawn on the GAME runtime as well as the bridge one, which is what makes
    // the toggle safe: register_event and unregister_event are called from the
    // render thread of the runtime being drawn, never from the bridge thread.
    ImGui::SeparatorText("Probe (P9.1) - acquisition lateral");
    {
        mgpu::probe::readout pr;
        mgpu::probe::read(pr);

        int pm = (int)pr.m;
        ImGui::TextUnformatted("Mode");
        ImGui::SameLine();
        bool changed = false;
        changed |= ImGui::RadioButton("off",   &pm, 0); ImGui::SameLine();
        changed |= ImGui::RadioButton("depth", &pm, 1); ImGui::SameLine();
        changed |= ImGui::RadioButton("mvec",  &pm, 2); ImGui::SameLine();
        changed |= ImGui::RadioButton("both",  &pm, 3);
        if (changed) mgpu::probe::set_mode((mgpu::probe::mode)pm);

        if (pm != 0)
        {
            char pb[320];
            snprintf(pb, sizeof pb,
                     "game device %s | %llu resources examined | %llu frames",
                     pr.game_device_found ? "found" : "NOT FOUND",
                     pr.examined, pr.frames);
            ImGui::TextUnformatted(pb);

            snprintf(pb, sizeof pb, "cost: depth %.0f ns/frame, mvec %.0f ns/frame",
                     pr.depth_ns_per_frame, pr.mvec_ns_per_frame);
            ImGui::TextUnformatted(pb);

            for (unsigned i = 0; i < pr.depth_n && i < 4; ++i)
            {
                snprintf(pb, sizeof pb, "depth #%u  %ux%u  binds=%llu clears=%llu", i,
                         pr.depth_top[i].width, pr.depth_top[i].height,
                         pr.depth_top[i].binds, pr.depth_top[i].clears);
                ImGui::TextUnformatted(pb);
            }
            for (unsigned i = 0; i < pr.mvec_n && i < 4; ++i)
            {
                snprintf(pb, sizeof pb, "mvec  #%u  %ux%u  srvs=%llu", i,
                         pr.mvec_top[i].width, pr.mvec_top[i].height,
                         pr.mvec_top[i].binds);
                ImGui::TextUnformatted(pb);
            }
            ImGui::TextDisabled("Watching only. Nothing is bound, nothing crosses the bus.");
        }
    }

    mgpu::psimple::draw_editor();   // toggle, open panel_simple.txt, export the row list

    ImGui::Separator();
    ImGui::TextDisabled("Do not change resolution, DLSS mode or presets while armed - disarm first.");
    ImGui::TextDisabled("Frame generation is untested. Changes here make this a tuning run.");

    // ---- V20: WHERE TO SEND A LOG ----
    //
    // NOT PROMOTION - THE PROJECT NEEDS OTHER PEOPLE'S LOGS. Two findings are
    // explicitly blocked on "needs more machines": an intermittent crash at
    // arm that has never reproduced on demand, and whether the corrected
    // motion-vector flag ghosts anywhere other than the one rig it was judged
    // on. A user who crashes and sees nothing has no idea a repo exists. A
    // user who crashes and sees this line becomes a data point.
    //
    // Plain copyable text on purpose. Nothing here opens a browser from inside
    // somebody's game, and the path to the log is spelled out because the
    // person reading it has just had something go wrong and should not have to
    // go hunting.
    ImGui::Spacing();
    ImGui::Separator();

    // ---- V25: THE INSTALL LAYOUT, AND IT SITS WITH THE BUG-REPORT LINE ----
    //
    // These two belong together. One says where to send a log when something
    // breaks; this one says what is most likely to be breaking. A file in the
    // wrong folder is not a cosmetic problem here - it is THE crash, proven
    // 2026-09-13: with nvngx_dlssnr.dll beside the executable, the title's own
    // Streamline loads it and binds NGX to the GAME'S GPU a second and a half
    // before this add-on's thread exists, and the neural stage then faults
    // inside NVIDIA's allocator and takes the process down.
    //
    // Cyberpunk never wanted that DLL. Our own 0.1.0 install instructions put
    // it there, so anyone upgrading is in the broken state by default and has
    // no way to know it. That is exactly the case a panel exists to catch.
    //
    // Coloured rather than TextDisabled when wrong: this is the one line in
    // this panel worth interrupting someone for.
    {
        const int layout = mgpu::gpu1::ui_install_layout();
        if (layout == 1)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f),
                               "INSTALL PROBLEM - the neural stage will crash this game.");
            ImGui::TextUnformatted("nvngx_dlssnr.dll is next to the game's exe. The game loads it");
            ImGui::TextUnformatted("there and claims the wrong GPU before this add-on starts.");
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                               "MOVE it into the mgpu folder next to the add-on, then restart.");
        }
        else if (layout == 2)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                               "nvngx_dlssnr.dll not found - neural rendering cannot start.");
            ImGui::TextUnformatted("Put it in the mgpu folder next to the add-on, then restart.");
        }
        else
        {
            ImGui::TextDisabled("Install layout OK - nvngx_dlssnr.dll is in its own folder.");
        }
        ImGui::Spacing();
    }

    ImGui::TextDisabled("Something wrong? Send ReShade.log from the game's exe folder to:");
    // [OURS] 2026-10-12: close the two-column layout and its wrap (this is the real
    // end of draw_mgpu_overlay - the first attempt landed in the next function).
    ImGui::TextDisabled("github.com/maohgad-web/Neural-coprocessor");}
#endif

// P1.5: the only event this add-on subscribes to that is raised on the GAME's
// render thread with the GAME's command list open. Everything it does is
// one-shot and self-disarming; after a single frame is captured it never
// touches that list again.
//
// The handle conversions live here rather than in gpu1_context.cpp so that
// file keeps its rule of holding no ReShade types - it takes the two native
// pointers and nothing else. get_native() returns uint64_t, not a pointer,
// so these are reinterpret_cast and not static_cast (P0_RECORD section 09).
// L3. Fired after ReShade has submitted the effects list for this frame and
// before the swapchain presents it - which is exactly the ordering the
// next-frame signal in stream_on_finish_effects was working around.
// ---- R138: THE GAME'S EFFECT RUNTIME NEVER RAN EFFECTS ----
//
// MEASURED on the issue 15 reporter's 007 First Light, eleven runs: no
// [P1.6] GAME line, no [R63], no arm, and NOTHING IN THE LOG SAYING WHY.
//
// The cause is structural and it is ours. Everything on the game side - the
// preset probe, the P9.1 frame tick, and the depth tap that keeps ReShade's
// depth buffer alive - hangs off reshade_finish_effects. That event only
// fires when ReShade actually runs an effect pass. On a runtime that loaded
// no effects it never fires at all, so every one of those goes silent
// together and the bridge waits for a depth buffer that nothing will ever
// produce.
//
// His log is the proof: 14 effects compiled, "[P1.6] BRIDGE ... 0 of 14", and
// no GAME line of any kind. The effects landed on the bridge runtime; the
// game's runtime enumerated nothing, so it never finished effects, so the
// add-on never heard from it.
//
// An absence cannot be seen by the code that the absence silences. So this
// counts PRESENTS, which arrive whatever the effect runtime is doing, and
// says so once when the game has presented plenty of frames and never once
// finished an effect pass. 600 is AutoArm's own threshold, deliberately: if
// the stream is about to try arming, this has already been decided.
std::atomic<bool> g_game_fx_seen{false};
std::atomic<unsigned long long> g_game_presents{0};
std::atomic<bool> g_r138_said{false};

// V65. See dcomp_set_visible. Returns false ALWAYS - true would block the
// overlay from opening, which is the opposite of the point. Registered
// unconditionally and inert when DcompOverlay=0, the same pattern the `present`
// subscription below already uses.
// ---- R158: ONE KEY, BOTH RUNTIMES ----
//
// THE DEFECT. With DcompOverlay 0 on one display the bridge is a real window
// over the game, and its ReShade runtime has its own overlay with its own key
// binding. Open the panel there and the bridge window holds the focus; the
// game is behind it and does not get the clicks, up to and including its own
// quit. R156 tried to solve it by removing the window while a panel was open
// and that disturbed the game's overlay, so the window stays.
//
// What is left is to stop the two runtimes disagreeing. If one keypress opens
// BOTH panels and the next closes both, then whichever window has the focus,
// the panel in front of the person is open and the other one is not sitting
// there holding a state nobody asked for.
//
// effect_runtime::open_overlay(bool, input_source) is API 20 and does exactly
// this. Two things make it delicate and both are handled below.
//
// ONE: THREADS. reshade_open_overlay fires on the thread of the runtime that
// fired it, and the two runtimes live on different threads - the game's render
// thread and the bridge thread. Calling into the other runtime from here is
// the same cross-thread move that V62 through V64 and then R156 were all spent
// learning not to make. So nothing is called across: a pending value is
// stored, and each runtime applies ITS OWN pending value from
// on_reshade_finish_effects, which runs on its own thread. The cost is one
// frame of skew on a panel toggle, which is not perceptible.
//
// TWO: THE ECHO. open_overlay fires reshade_open_overlay for the runtime it
// was called on. Mirrored blindly that is a ping-pong between the two
// runtimes that never settles. The echo flag below is set immediately before
// the call and consumed by the event it causes, so a mirrored open produces
// no further mirroring. It is PER RUNTIME rather than one global flag: a
// single flag lives on both threads at once and would swallow a real keypress
// on one runtime while the other was echoing.
//
// A runtime whose effect runtime never runs effects never applies its pending
// value. That degrades to today's behaviour - each key works on its own
// runtime - rather than to a stuck panel, which is the right direction.
static std::atomic<void *> g_rt_game{nullptr};
static std::atomic<void *> g_rt_bridge{nullptr};

#if defined(MGPU_HAVE_IMGUI)
// U26: once per present of each runtime, between ImGui's NewFrame and EndFrame. The game's runtime only counts (its
// picture is under the bridge window); the bridge's runtime counts and draws.
static void u26_on_overlay(reshade::api::effect_runtime *runtime)
{
    void *const rt = (void *)runtime;
    if (rt == nullptr) return;
    if (rt == g_rt_game.load(std::memory_order_relaxed)) { g_u26_n_game.fetch_add(1ull, std::memory_order_relaxed); return; }
    if (rt != g_rt_bridge.load(std::memory_order_relaxed)) return;
    g_u26_rt_bridge.store(rt, std::memory_order_relaxed);
    const unsigned long long n_out = g_u26_n_out.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    // WITH THE OUTPUT PROGRAM (2026-12-13, the user's screenshot of the start: "66 fps / latency 21.1 ms (PC n/a)" in the
    // corner of the game's logo): this window only stands in until the output program shows the picture, and that one
    // draws the same display with its own numbers. Not drawn here then (HostLink=0, the bridge's own output: as before).
    if (mgpu::hostlink::wanted()) return;
    u26_load();
    if (g_u26_loaded.load(std::memory_order_acquire) != 1) return;

    // rates over half a second
    static long long t0 = 0;
    static unsigned long long o0 = 0, g0 = 0;
    static float fps_out = 0.0f, fps_game = 0.0f;
    LARGE_INTEGER q{}, f{};
    QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
    if (t0 == 0) { t0 = q.QuadPart; o0 = n_out; g0 = g_u26_n_game.load(std::memory_order_relaxed); }
    else if (f.QuadPart > 0 && q.QuadPart - t0 >= f.QuadPart / 2)
    {
        const double secs = (double)(q.QuadPart - t0) / (double)f.QuadPart;
        const unsigned long long g1 = g_u26_n_game.load(std::memory_order_relaxed);
        fps_out = (float)((double)(n_out - o0) / secs);
        fps_game = (float)((double)(g1 - g0) / secs);
        t0 = q.QuadPart; o0 = n_out; g0 = g1;
    }

    const bool s_fps = g_u26_fps.load(std::memory_order_relaxed) != 0, s_game = g_u26_game.load(std::memory_order_relaxed) != 0;
    const bool s_ft = g_u26_ft.load(std::memory_order_relaxed) != 0, s_lat = g_u26_lat.load(std::memory_order_relaxed) != 0;
    if (!s_fps && !s_game && !s_ft && !s_lat) return;

    const ImGuiIO &io = ImGui::GetIO();
    const int c = g_u26_corner.load(std::memory_order_relaxed);
    const float m = 12.0f;
    const ImVec2 pos((c & 1) ? io.DisplaySize.x - m : m, (c & 2) ? io.DisplaySize.y - m : m);
    const ImVec2 piv((c & 1) ? 1.0f : 0.0f, (c & 2) ? 1.0f : 0.0f);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, piv);
    ImGui::SetNextWindowBgAlpha(0.45f);
    const float scale = (float)g_u26_scale10.load(std::memory_order_relaxed) / 10.0f;
    ImGui::PushFont(nullptr, ImGui::GetFontSize() * scale);
    const ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove |
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                                ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (ImGui::Begin("##mgpu_u26_osd", nullptr, fl))
    {
        char l[96];
        if (s_fps && s_ft)      { snprintf(l, sizeof l, "%.0f fps  %.1f ms", (double)fps_out, fps_out > 0.5f ? 1000.0 / (double)fps_out : 0.0); ImGui::TextUnformatted(l); }
        else if (s_fps)         { snprintf(l, sizeof l, "%.0f fps", (double)fps_out); ImGui::TextUnformatted(l); }
        else if (s_ft)          { snprintf(l, sizeof l, "%.1f ms", fps_out > 0.5f ? 1000.0 / (double)fps_out : 0.0); ImGui::TextUnformatted(l); }
        if (s_game)             { snprintf(l, sizeof l, "game %.1f fps", (double)fps_game); ImGui::TextUnformatted(l); }
        if (s_lat)
        {
            // U35: the two figures NVIDIA's overlay shows, in its order - render latency, then PC latency in brackets.
            // PC latency here runs to the BRIDGE's present of that frame (U27), so the second card's work is in it.
            const int us = g_u26_rl_us.load(std::memory_order_relaxed);
            const int tot = u27_total_us();
            if (us >= 0 && tot >= 0) snprintf(l, sizeof l, "latency %.1f ms (PC %.1f ms)", (double)us / 1000.0, (double)tot / 1000.0);
            else if (us >= 0)        snprintf(l, sizeof l, "latency %.1f ms (PC n/a)", (double)us / 1000.0);
            else                     snprintf(l, sizeof l, "latency n/a");
            ImGui::TextUnformatted(l);
        }
    }
    ImGui::End();
    ImGui::PopFont();
}
#endif

// -1 nothing pending, 0 close, 1 open.
static std::atomic<int> g_ov_pend_game{-1};
static std::atomic<int> g_ov_pend_bridge{-1};
static std::atomic<int> g_ov_source{0};
static std::atomic<bool> g_ov_echo_game{false};
static std::atomic<bool> g_ov_echo_bridge{false};

// R158. Classified here rather than in on_reshade_finish_effects because that
// event never fires on a runtime that runs no effects - measured on 007 First
// Light, where the GAME runtime enumerated nothing for a whole session (see
// R138). init_effect_runtime fires for every runtime either way.
// ---- R334: IS RESHADE'S EFFECT RUNTIME SYNC ON? Decided once, at the first runtime ----
//
// The built-in sync reads ReShade.ini [ADDON] SyncEffectRuntimes; absent, it turns
// itself on when openxr_loader.dll or openvr_api.dll is in the process. With two
// runtimes our tap enable ping-pongs inside ReShade until the stack overflows
// (SoD2). So: read the same key through the add-on API, apply the same absent
// rule from the module list, and when the sync is on tell the probe to stop
// enabling the tap for this session. No key of ours: the only session whose
// behaviour changes is the one that crashed. The value read is logged so a run
// proves the read, whatever the result.
static void r334_sync_guard_once(reshade::api::effect_runtime *runtime)
{
    static bool done = false;
    if (done) return;
    done = true;
    char val[32] = {};
    size_t vn = sizeof val - 1;
    const bool have = reshade::get_config_value(runtime, "ADDON", "SyncEffectRuntimes", val, &vn);
    const bool xr = GetModuleHandleW(L"openxr_loader.dll") != nullptr;
    const bool vr = GetModuleHandleW(L"openvr_api.dll") != nullptr;
    bool sync_on;
    if (have) sync_on = (val[0] == '1');
    else      sync_on = (xr || vr);
    char l[420];
    snprintf(l, sizeof l,
             "[MGPU][R334] ReShade Effect Runtime Sync: [ADDON] SyncEffectRuntimes=%s%s | openxr_loader.dll %s | "
             "openvr_api.dll %s -> sync %s. %s",
             have ? val : "absent", have ? "" : " (absent: on when OpenXR or OpenVR is loaded)",
             xr ? "loaded" : "not loaded", vr ? "loaded" : "not loaded", sync_on ? "ON" : "off",
             sync_on ? "The add-on will NOT switch the depth tap on itself this session (the sync would mirror "
                       "the enable between the game's and the bridge's runtimes until the game crashes). Enable "
                       "MGPU_DepthTap in the ReShade overlay, or add [ADDON] SyncEffectRuntimes=0 to ReShade.ini."
                     : "No change.");
    if (sync_on) mgpu::diag::warn(l); else mgpu::diag::info(l);
    mgpu::probe::set_tap_self_enable(!sync_on);
}

// ---- R335: IS 3DMIGOTO BESIDE THE GAME? Said once ----
//
// 3DMigoto ships as d3d11.dll + d3dx.ini in the game folder. It hooks
// CreateDXGIFactory2 in-process and refuses IDXGIFactory2 (its design; see
// create_present_chain, R335). The bridge's factory then fails with
// 0x80004002 before any arm. Detection only: the file pair beside the exe, and
// whether the d3d11.dll the process loaded is that file. The remedy is the
// Factory4=1 key (and, if the chain then stops at the IDXGISwapChain3
// QueryInterface, the next step is known - 3DMigoto refuses that interface too).
static void r335_migoto_note_once()
{
    static bool done = false;
    if (done) return;
    done = true;
    wchar_t exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return;
    wchar_t *cut = wcsrchr(exe, L'\\');
    if (cut == nullptr) return;
    cut[1] = L'\0';
    wchar_t dll[MAX_PATH], ini[MAX_PATH];
    swprintf(dll, MAX_PATH, L"%sd3d11.dll", exe);
    swprintf(ini, MAX_PATH, L"%sd3dx.ini", exe);
    const bool have_dll = GetFileAttributesW(dll) != INVALID_FILE_ATTRIBUTES;
    const bool have_ini = GetFileAttributesW(ini) != INVALID_FILE_ATTRIBUTES;
    if (!have_dll || !have_ini) return;
    bool loaded_from_game = false;
    if (HMODULE m = GetModuleHandleW(L"d3d11.dll"))
    {
        wchar_t path[MAX_PATH] = {};
        if (GetModuleFileNameW(m, path, MAX_PATH) != 0)
            loaded_from_game = (_wcsnicmp(path, exe, wcslen(exe)) == 0);
    }
    char l[400];
    snprintf(l, sizeof l,
             "[MGPU][R335] 3DMigoto is beside the game (d3d11.dll + d3dx.ini; the loaded d3d11.dll is %s). "
             "It refuses the IDXGIFactory2 interface the bridge asks for, so the present chain fails at "
             "CreateDXGIFactory2 with 0x80004002. Set Factory4=1 in mgpu.ini to ask for IDXGIFactory4 instead "
             "(0.5.0 discovery).",
             loaded_from_game ? "the one in the game folder" : "NOT the one in the game folder");
    mgpu::diag::warn(l);
}

// THE TAP'S FOLDER IS PUT INTO EffectSearchPaths (MGPU Link, 2026-12-07; the owner of this add-on asked for it).
// R142 above reads the game's ReShade.ini and says what is wrong, and leaves it alone. That fault came again with
// Wuthering Waves: ReShade put in as a file (no installer) writes EffectSearchPaths=.\ and nothing more, the game
// runtime never sees mgpu_depth_tap.fx, the arm holds for depth for ever, the output program is never started, and
// nothing on the screen says so. So: when a runtime begins, and mgpu_depth_tap.fx is where it ships, and none of that
// runtime's EffectSearchPaths reaches reshade-shaders\Shaders, that one folder is ADDED to the list - nothing is taken
// out or changed. ReShade reads its settings again when a list is set for a runtime, and effects are first loaded after
// this event, so it holds from this very start. FixEffectPath=0 in mgpu.ini: left alone, as before.
// The bridge's own runtime (ReShade2.ini, shipped with the folder in it) passes the test and is not touched.
static void tap_path_into_search(reshade::api::effect_runtime *runtime)
{
    char want[MAX_PATH * 2] = {};
    if (!tap_shader_dir(want, sizeof want)) return;
    {
        char file[MAX_PATH * 2 + 32];
        snprintf(file, sizeof file, "%smgpu_depth_tap.fx", want);
        wchar_t wfile[MAX_PATH * 2 + 32] = {};
        if (MultiByteToWideChar(CP_UTF8, 0, file, -1, wfile, (int)(sizeof wfile / sizeof wfile[0])) == 0) return;
        const DWORD at = GetFileAttributesW(wfile);
        if (at == INVALID_FILE_ATTRIBUTES || (at & FILE_ATTRIBUTE_DIRECTORY) != 0) return;   // not where it ships: nothing to point at
    }
    size_t need = 0;
    (void)reshade::get_config_value(runtime, "GENERAL", "EffectSearchPaths", nullptr, &need);
    char list[4096] = {};
    if (need > sizeof list - 64) return;   // a list this long is not rewritten: it could not be read whole
    size_t got_n = sizeof list - 64;
    const bool got = reshade::get_config_value(runtime, "GENERAL", "EffectSearchPaths", list, &got_n);
    if (!got) got_n = 0;
    // each entry ends with a 0; does one of them reach the folder?
    for (size_t i = 0; i < got_n;)
    {
        const char *e = list + i;
        const size_t len = strlen(e);
        char low[MAX_PATH * 2] = {};
        for (size_t k = 0; k < len && k + 1 < sizeof low; ++k)
        {
            char c = e[k];
            if (c == '/') c = '\\';
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            low[k] = c;
        }
        if (strstr(low, "reshade-shaders\\shaders") != nullptr) return;   // it does: nothing to do
        i += len + 1;
    }
    static int fix = -1;
    if (fix < 0) fix = u26_ini_int("FixEffectPath", 1, 0, 1);
    if (fix == 0)
    {
        mgpu::diag::warn("[MGPU][LINK] EffectSearchPaths of this ReShade runtime does not reach reshade-shaders\\Shaders, where "
                         "mgpu_depth_tap.fx is. FixEffectPath=0 in mgpu.ini: left as it is.");
        return;
    }
    // beside ReShade (the usual place): the folder as ReShade's own installer writes it; elsewhere: in full
    char add[MAX_PATH * 2 + 8] = ".\\reshade-shaders\\Shaders\\**";
    {
        char rs[MAX_PATH * 2] = {};
        size_t rn = sizeof rs - 2;
        reshade::get_reshade_base_path(rs, &rn);
        size_t rl = strlen(rs);
        if (rl != 0 && rs[rl - 1] != '\\' && rl + 1 < sizeof rs) { rs[rl] = '\\'; rs[rl + 1] = 0; ++rl; }
        char here[MAX_PATH * 2 + 32];
        snprintf(here, sizeof here, "%sreshade-shaders\\Shaders\\", rs);
        if (rl == 0 || _stricmp(here, want) != 0) snprintf(add, sizeof add, "%s**", want);
    }
    size_t n = got_n;
    if (n == 0)
    {   // no list in the file: ReShade's own default is the folder of the game, kept
        memcpy(list, ".\\", 3); n = 3;   // ".\" and its 0
    }
    const size_t al = strlen(add);
    if (n + al + 2 > sizeof list) return;
    memcpy(list + n, add, al + 1);
    n += al;   // the last entry's 0 is not counted: the list ends there
    reshade::set_config_value(runtime, "GENERAL", "EffectSearchPaths", list, n);
    char l[900];
    snprintf(l, sizeof l, "[MGPU][LINK] EffectSearchPaths of this ReShade runtime did not reach the folder mgpu_depth_tap.fx is in (%s). "
             "Added to the list: %s - nothing else in it was changed. Without it the game's depth never comes and MGPU Link does not "
             "start. FixEffectPath=0 in mgpu.ini: not done.", want, add);
    mgpu::diag::warn(l);
}

static void on_init_effect_runtime(reshade::api::effect_runtime *runtime)
{
    if (runtime == nullptr) return;
    tap_path_into_search(runtime);   // (2026-12-07) before the effects are first loaded
    r334_sync_guard_once(runtime);   // R334: before the D3D12 filter - SoD2 is a D3D11 title
    r335_migoto_note_once();         // R335
    reshade::api::device *dev = runtime->get_device();
    if (dev == nullptr || dev->get_api() != reshade::api::device_api::d3d12) return;

    mgpu::adapter::selection_result sel;
    mgpu::adapter::get_selection(sel);
    if (!sel.game_luid_known) return;

    auto *d12 = reinterpret_cast<ID3D12Device *>(dev->get_native());
    if (d12 == nullptr) return;
    const LUID l = d12->GetAdapterLuid();
    const bool is_game = (l.LowPart == sel.game_luid.LowPart &&
                          l.HighPart == sel.game_luid.HighPart);

    if (is_game) g_rt_game.store(runtime, std::memory_order_relaxed);
    else         g_rt_bridge.store(runtime, std::memory_order_relaxed);

    mgpu::live_panel::note_runtime(runtime, is_game);   // PanelOverPicture; off: returns at once
}

// R158. A runtime is reset on a swapchain resize, not only at shutdown, so a
// stale pointer here is a real hazard rather than a tidiness question. Cleared
// by identity: whichever slot holds this pointer loses it, and the pending
// value goes with it so a resize cannot deliver a toggle to a dead runtime.
static void on_destroy_effect_runtime(reshade::api::effect_runtime *runtime)
{
    if (runtime == nullptr) return;
    // R160. The POINTER is left alone and only the pending state is dropped.
    //
    // Clearing the pointer here is what killed the mirror at arm: a recreate
    // fires this, and nothing was guaranteed to put the pointer back. A stale
    // pointer is not the hazard it looks like either, because the only use of
    // it is an identity comparison against the runtime that just fired an
    // event - a dead runtime never fires one, so it never matches, and
    // R160's re-latch in on_reshade_finish_effects overwrites the slot with
    // the live pointer on the next frame that runtime draws.
    //
    // What MUST be dropped is the pending toggle. A value queued for a runtime
    // that is being torn down would otherwise be delivered to the recreated
    // one, opening a panel nobody asked for after an arm or a resize.
    void *r = runtime;
    if (g_rt_game.load(std::memory_order_relaxed) == r)
    {
        g_ov_pend_game.store(-1, std::memory_order_relaxed);
        g_ov_echo_game.store(false, std::memory_order_relaxed);
    }
    else if (g_rt_bridge.load(std::memory_order_relaxed) == r)
    {
        g_ov_pend_bridge.store(-1, std::memory_order_relaxed);
        g_ov_echo_bridge.store(false, std::memory_order_relaxed);
    }

    mgpu::live_panel::runtime_destroyed(runtime);   // PanelOverPicture; off: returns at once
}

//
// R156 WAS HERE AND WAS REVERTED. It added an `else` that hid the bridge
// WINDOW while any overlay was open, mirroring what this function already does
// to the composed visual. The hiding itself worked - the game took clicks
// immediately - but with the window gone the GAME's own ReShade overlay
// sizzled, measured 2026-09-17. Do not reintroduce it: the defect is not in
// the trigger or the gating, both of which were correct, it is that removing
// the bridge's window from the desktop while the game is presenting disturbs
// the game's own overlay. DcompOverlay=1 does not have this problem because
// unrooting a visual is not the same operation as hiding a window.
static bool on_reshade_open_overlay(reshade::api::effect_runtime *runtime, bool open,
                                    reshade::api::input_source source)
{
    // MGPU Link: while the output program shows the frames, Home is its panel's key and the game side's panel does not
    // open. Closing is never held.
    // Only the game's runtime is asked: it is the one the keyboard reaches.
    if (open && static_cast<void *>(runtime) == g_rt_game.load(std::memory_order_relaxed) && mgpu::hostlink::blocks_game_panel())
        return true;
    if (mgpu::gpu1::dcomp_overlay_mode())
    {
        // PanelOverPicture (N01950, live_panel.cpp). Off: straight through to
        // the shipped two lines below (V65).
        if (mgpu::live_panel::on())
        {
            void *g = g_rt_game.load(std::memory_order_relaxed);
            void *b = g_rt_bridge.load(std::memory_order_relaxed);
            void *r = runtime;
            // The GPU 1 side is R158's bridge slot OR the panel's host - on a
            // rig with several GPU 1 runtimes they are not the same object.
            const bool r_gpu1 = (r == b) || mgpu::live_panel::is_host(r);

            // Our own echo first, as R158 does: open_overlay on a runtime fires
            // this event on that same runtime.
            if (r == g && g_ov_echo_game.exchange(false, std::memory_order_relaxed)) return false;
            if (r_gpu1 && g_ov_echo_bridge.exchange(false, std::memory_order_relaxed))
            {
                mgpu::live_panel::set_live(open);
                return false;
            }

            if (r == g)
            {
                if (b == nullptr || !mgpu::gpu1::dcomp_visual_rooted())
                {
                    // No GPU 1 runtime yet, or the visual is not on screen (not
                    // armed, or CTRL+ALT+F6 peeking): the panel would be drawn
                    // where nobody sees it. The shipped behaviour is right here.
                    if (open)
                    {
                        static std::atomic<int> said{0};
                        if (said.exchange(1, std::memory_order_relaxed) == 0)
                        {
                            char l[360];
                            snprintf(l, sizeof l,
                                     "[MGPU][R294] overlay opened with no neural picture on screen (GPU 1 runtime "
                                     "%s, visual %s): the shipped behaviour (V65) - the visual steps aside.",
                                     (b == nullptr) ? "absent" : "present",
                                     mgpu::gpu1::dcomp_visual_rooted() ? "rooted" : "not rooted");
                            mgpu::diag::info(l);
                        }
                    }
                    if (mgpu::strace::on()) mgpu::strace::ev(mgpu::strace::R_GT_OVERLAY, "overlay-toggle", open ? "open (visual unroots)" : "close (visual roots)");   // R313
                    // MGPU Link: the output program's window steps aside for the overlay too, and when the overlay
                    // closes while frames go to that program the add-on's own picture stays hidden (nothing presents it).
                    mgpu::hostlink::overlay(open);
                    mgpu::gpu1::dcomp_set_visible(!open && !mgpu::hostlink::owns_picture());
                    return false;
                }

                if (!open) return false;   // a close on the game's runtime we did not cause: nothing to do

                // The overlay key on the game's runtime: refuse it there (it would
                // be under the visual) and move it to the GPU 1 runtime.
                const bool want = !mgpu::live_panel::live();
                mgpu::live_panel::set_live(want);
                g_ov_source.store((int)source, std::memory_order_relaxed);
                g_ov_pend_bridge.store(want ? 1 : 0, std::memory_order_relaxed);
                mgpu::diag::info(want
                    ? "[MGPU][R294] panel open: refused on the game's runtime, opened on the GPU 1 runtime over "
                      "the neural frame. The game's input is blocked while the panel is drawn (R293)."
                    : "[MGPU][R294] panel close: the GPU 1 runtime's panel is closed; the game's input is released.");
                return true;    // block: ReShade leaves the overlay closed on the game's runtime
            }

            if (r_gpu1)
            {
                // The GPU 1 runtime's own state changed (ESC, or a close we did
                // not queue): keep ours in step.
                mgpu::live_panel::set_live(open);
                return false;
            }
            return false;
        }
        if (mgpu::strace::on()) mgpu::strace::ev(mgpu::strace::R_GT_OVERLAY, "overlay-toggle", open ? "open (visual unroots)" : "close (visual roots)");   // R313
        mgpu::hostlink::overlay(open);   // MGPU Link: as above
        mgpu::gpu1::dcomp_set_visible(!open && !mgpu::hostlink::owns_picture());
        return false;   // dcomp mode has no window to disagree with
    }

    // R158. See above. Gated to the one measured configuration.
    if (!mgpu::gpu1::dcomp_explicit_off_single_display()) return false;

    void *g = g_rt_game.load(std::memory_order_relaxed);
    void *b = g_rt_bridge.load(std::memory_order_relaxed);
    void *r = runtime;

    // Consume our own echo BEFORE deciding to mirror, or this open is
    // attributed to the person and bounced back to where it came from.
    if (r == g && g_ov_echo_game.exchange(false, std::memory_order_relaxed))   return false;
    if (r == b && g_ov_echo_bridge.exchange(false, std::memory_order_relaxed)) return false;

    // Both runtimes have to be known. Until the second one initialises this
    // does nothing, which is today's behaviour rather than half of the new one.
    if (g == nullptr || b == nullptr) return false;

    g_ov_source.store((int)source, std::memory_order_relaxed);
    if      (r == g) g_ov_pend_bridge.store(open ? 1 : 0, std::memory_order_relaxed);
    else if (r == b) g_ov_pend_game.store(open ? 1 : 0, std::memory_order_relaxed);
    else             return false;   // neither: nothing to mirror to

    // R160. SAID ONCE, because R158 shipped with no logging at all and a whole
    // run came back as "it stopped working" with nothing in the file to say at
    // which link. One line proves the mirror was reached; the absence of it
    // now means the gate or the identity, not the apply.
    {
        static std::atomic<bool> said{false};
        if (!said.exchange(true, std::memory_order_relaxed))
            mgpu::diag::info("[MGPU][R160] overlay mirror is live - a keypress on one runtime is "
                             "now queued for the other. Said once. IF THE KEY STOPS MOVING BOTH "
                             "PANELS LATER IN THE RUN this line is still the last word on it: "
                             "the queue is refilled from the runtime's own frame, so the link "
                             "that can still fail is the apply, not the identity.");
    }

    return false;   // never block the overlay that was actually asked for
}

// D2.0: after the game's Present returns; anchor=finish sleeps here. Off
// (one load each) unless StallWatch / OwnReflex are set.
static void on_finish_present(reshade::api::command_queue *queue, reshade::api::swapchain *swapchain)
{
    mgpu::stallwatch::scope sw(mgpu::stallwatch::S_FINISH_CB);
    if (swapchain != nullptr)
        mgpu::own_reflex::on_finish_present(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
    // R404 (SignalAt=2): the produced-count signal of this frame, on the game's chain only. A plain read unless the key is 2.
    // R408: D3D12 only - on a DX11 title the queue native is an ID3D11DeviceContext (the crash noted over on_reshade_finish_effects).
    if (queue != nullptr && swapchain != nullptr && queue->get_device() != nullptr &&
        queue->get_device()->get_api() == reshade::api::device_api::d3d12 &&
        reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())) == g_r353_game_chain.load(std::memory_order_relaxed))
        mgpu::gpu1::stream_on_finish_present(reinterpret_cast<void *>(static_cast<uintptr_t>(queue->get_native())));
    // U7 (local build): the frame cap, after the frame was sealed and presented (see the note in on_present).
    // U2: FrameCapSync first; FrameCap when it is off or the display's clock cannot be read.
    if (queue != nullptr && swapchain != nullptr)
    {
        const int fcs = mgpu::t119::frame_cap_sync();
        const bool synced = (fcs != 0) && mgpu_frame_cap_sync_tick(swapchain, fcs);
        if (!synced && mgpu::t119::frame_cap() != 0) mgpu_frame_cap_tick(swapchain);    // T1.1 (FrameCap=20..500)
        else if (!synced) mgpu_u23_lock_tick(swapchain);                                // U23 (FGLock=1): only when neither cap is set
    }
}

// ---- MGPU Link (2026-12-05): THE HUD-LESS FRAME, FOUND IN THE GAME'S OWN COMMANDS ----
// Frame generation on the output side gets the finished frame, HUD and all, and smears the HUD. Crimson Desert hands
// Streamline no HUD-less colour while its own frame generation is off (the census of 2026-12-05, [HP1]). So it is
// taken where "RenoDX - Crimson Desert" finds its "After Tone Map" point (read out of that add-on; notes in the
// project, nr_ngx-hook-points):
//   1 the game binds the pipeline of its tone mapping shader - a compute shader whose compiled file has the CRC-32
//     0xC8F3C12C or 0xD5EB7D0B (RenoDX knows shaders by that) - on a command list: that list is "armed";
//   2 the first texture of the frame's size that a ResourceBarrier call on that list turns from UNORDERED_ACCESS into
//     a shader resource is the picture right after tone mapping, before the HUD is drawn: it is copied there, in the
//     game's list, into the slot of the frame (mgpu::hostlink::hl_copy), with ReShade's own barrier around the copy.
// Nothing of the game's is changed. With LinkHudLess=0 (or no link) every handler returns after one load. A game with
// no such shader is simply never armed. Whether what was taken is really the frame without its HUD is measured on the
// output side, every frame, before it is used there.
namespace hlfind
{
const uint32_t kTonemap[2] = { 0xC8F3C12Cu, 0xD5EB7D0Bu };
// THE TONE MAPPING SHADER, LEARNED (2026-12-12; host_link.hpp says why): the one found and kept in mgpu.ini counts like the
// two above from the start of the next run.
bool is_tonemap(uint32_t crc)
{
    if (crc == kTonemap[0] || crc == kTonemap[1]) return true;
    const unsigned kept = mgpu::hostlink::tonemap_crc_saved();
    return kept != 0u && crc == kept;
}
std::atomic<int> g_want{-1};
std::atomic<uint64_t> g_pipe[8];
std::atomic<unsigned> g_pipe_n{0};
// A PLACE FOR A PIPELINE (2026-12-06): the 8 places were given out once and never again - a game that makes its
// pipelines anew (a change of its graphics options; Cyberpunk 2077 makes 4 of its final pass at the start) had none
// left after the eighth, and its HUD was not taken until it was started again. Now: a place whose pipeline was
// destroyed is given out again, the same pipeline is not written twice, and two threads cannot take the same place.
// The count only grows (it also says "this game has a way of its own").
std::mutex g_slot_mx;
bool slot_put(std::atomic<uint64_t> *slots, std::atomic<unsigned> &count, uint64_t h)
{
    std::lock_guard<std::mutex> lk(g_slot_mx);
    const unsigned n = count.load(std::memory_order_relaxed);
    for (unsigned i = 0u; i < n; ++i) if (slots[i].load(std::memory_order_relaxed) == h) return true;
    for (unsigned i = 0u; i < n; ++i)
        if (slots[i].load(std::memory_order_relaxed) == 0ull) { slots[i].store(h, std::memory_order_relaxed); return true; }
    if (n >= 8u) return false;
    slots[n].store(h, std::memory_order_relaxed);
    count.store(n + 1u, std::memory_order_release);
    return true;
}
void slot_clear(std::atomic<uint64_t> *slots, const std::atomic<unsigned> &count, uint64_t h)
{
    const unsigned n = count.load(std::memory_order_acquire);
    if (n == 0u) return;
    std::lock_guard<std::mutex> lk(g_slot_mx);
    for (unsigned i = 0u; i < n; ++i) if (slots[i].load(std::memory_order_relaxed) == h) slots[i].store(0ull, std::memory_order_relaxed);
}
// THE UI LAYER (2026-12-06, from the record of 2026-12-06 01:53, Cyberpunk 2077): the game draws its HUD into an
// R8G8B8A8_UNORM_SRGB texture of the frame's size of its own, and ONE final pass (pixel shader CRC-32 0xDC2FD8BE) lays
// it over the scene while it writes the HDR10 back buffer - so there is no picture without the HUD anywhere. What
// there is: the HUD layer itself. Frame generation takes that as well (UI colour and alpha, Streamline's BufferType 23),
// so it goes across in the HUD-less region (MGPU_LINK_HAS_UI) and the output program makes it into that.
//   which texture: the last texture of the frame's size, R8G8B8A8, to go from RENDER_TARGET to a PIXEL shader resource
//                  (the HUD layer is read by the final pass; the game's other R8G8B8A8 target goes to non-pixel only);
//   when:          the final pass's pipeline bound - copied there, on that list, before its draw.
const uint32_t kUiComposite = 0xDC2FD8BEu;
// THE UI LAYER'S FINAL PASS, LEARNED (2026-12-13; host_link.hpp says why): the one found and kept in mgpu.ini counts like
// the one above from the start of the next run.
bool is_ui_composite(uint32_t crc)
{
    if (crc == 0u) return false;
    if (crc == kUiComposite) return true;
    const unsigned kept = mgpu::hostlink::ui_crc_saved();
    return kept != 0u && crc == kept;
}
std::atomic<uint64_t> g_ui_pipe[8];
std::atomic<unsigned> g_ui_pipe_n{0};
std::atomic<uint64_t> g_ui_res{0};
std::atomic<uint64_t> g_ui_seen_frame{0};
std::atomic<uint32_t> g_ui_state{0};   // the state it went to (put back to it after the copy)
std::atomic<unsigned long long> g_ui_taken{0}, g_ui_none{0};
// THE UI LAYER, FOUND BY ITSELF (2026-12-06; EXPERIMENTAL, LinkUiAuto=1 - the output program's panel): in a game with no
// way of its own (no tone mapping shader of Crimson Desert's, no final pass of Cyberpunk 2077's) the same is looked for
// without a shader's name: the last texture of the frame's size, 8 bits a channel with alpha, to go from RENDER_TARGET
// to a pixel shader resource, taken when the back buffer is next bound as a render target (the pass that writes the
// picture - where a HUD layer would be laid over it). A wrong texture (one that covers the frame) is turned away by the
// output program, which measures how much of the frame it covers.
bool ui_auto_now() { return g_pipe_n.load(std::memory_order_relaxed) == 0u && mgpu::hostlink::hl_is_ui(); }
bool ui_watch() { return g_ui_pipe_n.load(std::memory_order_relaxed) != 0u || ui_auto_now(); }
// what the search saw (2026-12-06, Star Wars Jedi: Survivor: nothing taken): back buffer binds, and every texture of the
// frame's size going from RENDER_TARGET to a pixel shader resource, by its format (the first 6 formats)
std::atomic<unsigned long long> g_ui_bb_binds{0}, g_ui_draw_takes{0};
// The other moment (2026-12-06, the record of Star Wars Jedi: Survivor, Unreal Engine 4 in HDR): the final pass binds its
// target first, then makes the HUD layer (B8G8R8A8, R7) readable, then draws - on the same list - and its target was
// never one of the chain's back buffers as ReShade names them. So: the HUD layer made readable on a list, and the next
// draw of that list into a target of the frame's size that is not 8 bits a channel = the pass that lays it over.
// list -> its render target's format, if of the frame's size (0 = not). No lock (2026-12-06): it is written at every
// render target bind of the game while the search runs, on every thread that records - a table of atomics, the list's
// pointer its key. 16 places looked at from the key's own; all 16 another list's: the first is given to this list.
struct uirt_slot { std::atomic<uint64_t> key; std::atomic<unsigned> fmt; };
uirt_slot g_uirt[1024];
inline unsigned uirt_at(uint64_t k) { return static_cast<unsigned>(((k >> 4) * 0x9E3779B97F4A7C15ull) >> 54); }
void uirt_set(uint64_t k, unsigned f)
{
    if (k == 0ull) return;
    const unsigned h = uirt_at(k);
    for (unsigned i = 0u; i < 16u; ++i)
    {
        uirt_slot &s = g_uirt[(h + i) & 1023u];
        uint64_t have = s.key.load(std::memory_order_relaxed);
        if (have == 0ull && s.key.compare_exchange_strong(have, k, std::memory_order_relaxed)) have = k;
        if (have == k) { s.fmt.store(f, std::memory_order_relaxed); return; }
    }
    uirt_slot &s = g_uirt[h & 1023u];
    s.fmt.store(0u, std::memory_order_relaxed);
    s.key.store(k, std::memory_order_relaxed);
    s.fmt.store(f, std::memory_order_relaxed);
}
unsigned uirt_get(uint64_t k)
{
    const unsigned h = uirt_at(k);
    for (unsigned i = 0u; i < 16u; ++i)
    {
        const uirt_slot &s = g_uirt[(h + i) & 1023u];
        const uint64_t have = s.key.load(std::memory_order_relaxed);
        if (have == k) return s.fmt.load(std::memory_order_relaxed);
        if (have == 0ull) return 0u;
    }
    return 0u;
}
std::atomic<uint64_t> g_ui_pend_cmd{0};
bool ui_fmt8(unsigned f) { return f == 27u || f == 28u || f == 29u || f == 87u || f == 90u || f == 91u; }
std::atomic<unsigned> g_ui_fmt[6];
std::atomic<unsigned long long> g_ui_fmt_n[6];
void ui_tally(unsigned f)
{
    for (int i = 0; i < 6; ++i)
    {
        unsigned have = g_ui_fmt[i].load(std::memory_order_relaxed);
        if (have == 0u && g_ui_fmt[i].compare_exchange_strong(have, f)) have = f;
        if (have == f) { g_ui_fmt_n[i].fetch_add(1ull, std::memory_order_relaxed); return; }
    }
}
struct armed_t { uint64_t cmd; uint64_t frame; unsigned stage; uint64_t rt; };   // stage 0 tone mapping bound, 1 its output seen; rt: the list's render target now
std::mutex g_mx;
armed_t g_armed[8] = {};
std::atomic<unsigned> g_armed_n{0};
std::atomic<uint64_t> g_frame{0};
std::atomic<unsigned long long> g_binds{0}, g_taken{0}, g_size_miss{0};
std::atomic<unsigned> g_said_pipe{0};
bool want()
{
    int w = g_want.load(std::memory_order_relaxed);
    if (w < 0) { w = mgpu::hostlink::hudless_wanted() ? 1 : 0; g_want.store(w, std::memory_order_relaxed); }
    return w != 0;
}
uint32_t crc32(const void *data, size_t n)
{
    static uint32_t table[256];
    static std::once_flag once;
    std::call_once(once, [] {
        for (uint32_t i = 0; i < 256u; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
    });
    uint32_t c = 0xFFFFFFFFu;
    const unsigned char *p = static_cast<const unsigned char *>(data);
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// ---- THE FRAME AFTER TONE MAPPING, RECORDED (2026-12-05, PrintScreen) ----
// What the tone mapping shader writes is the scene in a log encoding; the game's final pass after it applies its
// colour grading, a vignette and sharpening and writes the HDR10 picture the HUD is then drawn on (measured from the
// two pictures PrintScreen kept, 2026-12-05 23:44). To take THAT picture, the point between the final pass and the
// first HUD draw has to be known. PrintScreen (the game's thread sees it at the game's present) records, for one frame,
// every event from the tone mapping shader's bind to the game's present: pipelines with the CRC-32 of their shaders,
// render targets and render passes, draws and dispatches, copies, and barriers of textures of the frame's size - and
// writes it to the log ([MGPU][HL-REC]). Nothing is changed by it.
std::mutex g_rec_mx;
std::atomic<int> g_rec{0};                       // 0 idle, 1 asked for (PrintScreen), 2 recording, 3 writing
std::unordered_map<uint64_t, std::array<uint32_t, 3>> g_pipe_crc;   // pipeline -> CRC-32 of its VS, PS, CS (0 = none)
std::vector<std::string> g_rec_lines;
std::unordered_map<uint64_t, unsigned> g_rec_cmd, g_rec_res;
std::unordered_map<uint64_t, uint32_t> g_rec_cs;   // the list's compute shader bound now (CRC-32), written with its dispatches
std::unordered_map<uint64_t, bool> g_rec_big;   // the list draws to a target of the frame's size (or the back buffer) now
bool rec_big_locked(reshade::api::command_list *c)
{
    auto it = g_rec_big.find(reinterpret_cast<uint64_t>(c));
    return it != g_rec_big.end() && it->second;
}
uint64_t g_rec_last_draw_cmd = 0; unsigned g_rec_draws = 0;
std::atomic<uint64_t> g_bb[4];
std::atomic<unsigned> g_bb_w{0u}, g_bb_h{0u};   // the back buffer's size (the game's present)
// The size the record calls "the frame's size": the stream's when the HUD-less copy is live (Crimson Desert), otherwise
// the back buffer's - in a game with no known way the HUD-less region is never laid out, so the stream's size is not
// given (2026-12-06, Cyberpunk: the record came back with no render target and no barrier in it).
bool rec_size(unsigned &w, unsigned &h)
{
    if (mgpu::hostlink::hl_size(w, h)) return true;
    w = g_bb_w.load(std::memory_order_relaxed); h = g_bb_h.load(std::memory_order_relaxed);
    return w != 0u && h != 0u;
}
uint64_t g_hl_res = 0;                           // the texture taken as the HUD-less frame (the tone mapping's output)
void rec_flush_draws_locked()
{
    if (g_rec_draws != 0u && g_rec_lines.size() < 3000u)
    {
        char l[96];
        snprintf(l, sizeof l, "L%u  %u draw(s)", g_rec_cmd[g_rec_last_draw_cmd], g_rec_draws);
        g_rec_lines.emplace_back(l);
    }
    g_rec_draws = 0u; g_rec_last_draw_cmd = 0;
}
unsigned rec_cmd_locked(reshade::api::command_list *c)
{
    const uint64_t k = reinterpret_cast<uint64_t>(c);
    auto it = g_rec_cmd.find(k);
    if (it != g_rec_cmd.end()) return it->second;
    const unsigned n = (unsigned)g_rec_cmd.size() + 1u;
    g_rec_cmd.emplace(k, n);
    return n;
}
std::string rec_res_locked(reshade::api::device *dev, reshade::api::resource r)
{
    if (r.handle == 0) return "none";
    unsigned id;
    auto it = g_rec_res.find(r.handle);
    if (it != g_rec_res.end()) id = it->second;
    else { id = (unsigned)g_rec_res.size() + 1u; g_rec_res.emplace(r.handle, id); }
    char l[120];
    const reshade::api::resource_desc d = dev != nullptr ? dev->get_resource_desc(r) : reshade::api::resource_desc{};
    const char *tag = "";
    if (r.handle == g_hl_res) tag = " =THE TONE MAPPING'S OUTPUT";
    for (int i = 0; i < 4; ++i) if (r.handle == g_bb[i].load(std::memory_order_relaxed)) tag = " =BACK BUFFER";
    if (d.type == reshade::api::resource_type::texture_2d)
        snprintf(l, sizeof l, "R%u(%ux%u f%u%s)", id, d.texture.width, d.texture.height, (unsigned)d.texture.format, tag);
    else snprintf(l, sizeof l, "R%u(type %u%s)", id, (unsigned)d.type, tag);
    return l;
}
void rec_line_locked(reshade::api::command_list *c, const std::string &what)
{
    if (g_rec_lines.size() >= 3000u) return;
    rec_flush_draws_locked();
    char l[40];
    snprintf(l, sizeof l, "L%u  ", rec_cmd_locked(c));
    g_rec_lines.emplace_back(std::string(l) + what);
}
bool rec_on() { return g_rec.load(std::memory_order_relaxed) == 2; }
void ui_take(reshade::api::command_list *cmd_list);
void ul_draw(reshade::api::command_list *c);
bool on_draw(reshade::api::command_list *c, uint32_t, uint32_t, uint32_t, uint32_t)
{
    ul_draw(c);   // see THE UI LAYER'S FINAL PASS, LEARNED (nothing waiting: one load)
    if (g_ui_pend_cmd.load(std::memory_order_relaxed) == reinterpret_cast<uint64_t>(c) && c != nullptr &&
        g_ui_pipe_n.load(std::memory_order_relaxed) == 0u && ui_auto_now())
    {   // THE UI LAYER, FOUND BY ITSELF: the draw after it was made readable on this list
        const unsigned f = uirt_get(reinterpret_cast<uint64_t>(c));
        if (f != 0u && !ui_fmt8(f))
        {
            uint64_t me = reinterpret_cast<uint64_t>(c);
            if (g_ui_pend_cmd.compare_exchange_strong(me, 0ull))
            {
                g_ui_draw_takes.fetch_add(1ull, std::memory_order_relaxed);
                ui_take(c);
            }
        }
    }
    if (!rec_on()) return false;
    std::lock_guard<std::mutex> lk(g_rec_mx);
    const uint64_t k = reinterpret_cast<uint64_t>(c);
    if (!rec_big_locked(c)) return false;   // only draws into the frame's size are written down
    if (g_rec_draws != 0u && g_rec_last_draw_cmd != k) rec_flush_draws_locked();
    (void)rec_cmd_locked(c);
    g_rec_last_draw_cmd = k; ++g_rec_draws;
    return false;
}
bool on_draw_indexed(reshade::api::command_list *c, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) { return on_draw(c, 0, 0, 0, 0); }
bool on_dispatch(reshade::api::command_list *c, uint32_t x, uint32_t y, uint32_t z)
{
    if (!rec_on()) return false;
    if (static_cast<unsigned long long>(x) * y < 2000ull) return false;   // only dispatches over a whole screen
    std::lock_guard<std::mutex> lk(g_rec_mx);
    auto it = g_rec_cs.find(reinterpret_cast<uint64_t>(c));
    char l[96]; snprintf(l, sizeof l, "dispatch %ux%ux%u (CS %08X)", x, y, z, it != g_rec_cs.end() ? it->second : 0u);
    rec_line_locked(c, l);
    return false;
}
bool on_indirect(reshade::api::command_list *c, reshade::api::indirect_command t, reshade::api::resource, uint64_t, uint32_t n, uint32_t)
{
    if (!rec_on()) return false;
    std::lock_guard<std::mutex> lk(g_rec_mx);
    if (!rec_big_locked(c)) return false;   // only indirect draws into the frame's size
    char l[96]; snprintf(l, sizeof l, "indirect type %u x%u", (unsigned)t, n);
    rec_line_locked(c, l);
    return false;
}
// ---- THE TONE MAPPING SHADER, LEARNED (2026-12-12) ----
// Crimson Desert's update of 2026-12-11 changed its tone mapping shader: the CRC-32 above was never seen again, and with
// it the HUD-less frame was gone ("no way to it is known in this game" at every arm). So, while no way of the game's is
// known, the steps on_barrier takes the picture by are followed for EVERY compute shader at once: on a list, a compute
// shader bound (its CRC-32); then the first texture of the frame's size that list turns from UNORDERED_ACCESS into a
// shader resource (that shader's output); then a texture of the frame's size the same list turns from RENDER_TARGET
// into a shader resource while it draws into another texture of the frame's size (the HUD's texture done, the picture
// under it). The shader that does this in (nearly) every frame, and no other half as often, is the tone mapping: kept in
// mgpu.ini (LinkTonemapCrc) for the next start, and its pipelines are watched from now on (an arm that comes after this
// - the output program started again - lays out the HUD-less region). Nothing of the game's is changed. At most 3 rounds
// of 600 frames, each round's result in the log, then no more looking in this run. LinkTonemapLearn=0: none of it.
std::mutex g_learn_mx;
struct learn_list { uint32_t cs = 0u; uint32_t cand = 0u; unsigned stage = 0u; uint64_t rt = 0ull; };
std::unordered_map<uint64_t, learn_list> g_learn_lists;
struct learn_hit { unsigned n = 0u; uint64_t frame = ~0ull; };
std::unordered_map<uint32_t, learn_hit> g_learn_hits;
std::atomic<int> g_learn{-1};          // -1 not decided yet, 0 off or done, 1 looking
std::atomic<uint64_t> g_learn_from{0};
unsigned g_learn_round = 0u;
std::atomic<bool> g_tm_found{false};   // the tone mapping found in this run: the UI layer's final pass is not looked for
bool learning()
{
    int l = g_learn.load(std::memory_order_relaxed);
    if (l < 0)
    {
        l = (want() && mgpu::hostlink::tonemap_learn_wanted()) ? 1 : 0;
        g_learn.store(l, std::memory_order_relaxed);
    }
    if (l == 0) return false;
    // a way of the game's own is known (a known shader, Cyberpunk 2077's final pass, the experimental search): nothing to look for
    return g_pipe_n.load(std::memory_order_relaxed) == 0u && g_ui_pipe_n.load(std::memory_order_relaxed) == 0u &&
           !mgpu::hostlink::hl_source_known();
}
bool learn_frame_size(reshade::api::device *dev, uint64_t r, unsigned fw, unsigned fh)
{
    if (dev == nullptr || r == 0ull) return false;
    const reshade::api::resource_desc d = dev->get_resource_desc(reshade::api::resource{ r });
    return d.type == reshade::api::resource_type::texture_2d && d.texture.width == fw && d.texture.height == fh;
}
void learn_bind(reshade::api::command_list *c, reshade::api::pipeline p)
{
    uint32_t cs = 0u;
    {
        std::lock_guard<std::mutex> lk(g_rec_mx);
        auto it = g_pipe_crc.find(p.handle);
        if (it != g_pipe_crc.end()) cs = it->second[2];
    }
    if (cs == 0u) return;
    std::lock_guard<std::mutex> lk(g_learn_mx);
    if (g_learn_lists.size() > 4096u) g_learn_lists.clear();
    learn_list &e = g_learn_lists[reinterpret_cast<uint64_t>(c)];
    e.cs = cs;
    if (e.stage != 1u) { e.stage = 0u; e.cand = 0u; }   // a shader whose output was seen stays the one, as an armed list does
}
void learn_rt(reshade::api::command_list *c, uint64_t res)
{
    std::lock_guard<std::mutex> lk(g_learn_mx);
    auto it = g_learn_lists.find(reinterpret_cast<uint64_t>(c));
    if (it != g_learn_lists.end()) it->second.rt = res;
}
void learn_reset(reshade::api::command_list *c)
{
    std::lock_guard<std::mutex> lk(g_learn_mx);
    g_learn_lists.erase(reinterpret_cast<uint64_t>(c));
}
void learn_barrier(reshade::api::command_list *c, uint32_t count, const reshade::api::resource *res,
                   const reshade::api::resource_usage *was_s, const reshade::api::resource_usage *now_s)
{
    const unsigned fw = g_bb_w.load(std::memory_order_relaxed), fh = g_bb_h.load(std::memory_order_relaxed);
    reshade::api::device *const dev = c->get_device();
    if (fw == 0u || fh == 0u || dev == nullptr) return;
    const uint32_t ua = static_cast<uint32_t>(reshade::api::resource_usage::unordered_access);
    const uint32_t sr = static_cast<uint32_t>(reshade::api::resource_usage::shader_resource);
    const uint32_t rtu = static_cast<uint32_t>(reshade::api::resource_usage::render_target);
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_learn_mx);
    auto it = g_learn_lists.find(reinterpret_cast<uint64_t>(c));
    if (it == g_learn_lists.end() || it->second.stage >= 2u) return;
    learn_list &e = it->second;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t was = static_cast<uint32_t>(was_s[i]), now = static_cast<uint32_t>(now_s[i]);
        if ((now & sr) == 0u || (now & ua) != 0u || res[i].handle == 0) continue;
        if (e.stage == 0u ? (was & ua) == 0u : (was & rtu) == 0u) continue;
        if (!learn_frame_size(dev, res[i].handle, fw, fh)) continue;
        if (e.stage == 0u) { e.cand = e.cs; e.stage = 1u; return; }
        if (e.rt != 0ull && e.rt != res[i].handle && learn_frame_size(dev, e.rt, fw, fh))
        {
            learn_hit &h = g_learn_hits[e.cand];
            if (h.frame != frame) { h.frame = frame; ++h.n; }
        }
        e.stage = 2u;
        return;
    }
}
// at the game's present: a round of 600 frames done - what was seen, and the shader if one stands out
void learn_present(uint64_t f)
{
    uint64_t from = g_learn_from.load(std::memory_order_relaxed);
    if (from == 0ull) { g_learn_from.store(f, std::memory_order_relaxed); return; }
    if (f - from < 600ull) return;
    std::vector<std::pair<unsigned, uint32_t>> seen;
    {
        std::lock_guard<std::mutex> lk(g_learn_mx);
        for (const auto &h : g_learn_hits) seen.emplace_back(h.second.n, h.first);
        g_learn_hits.clear();
    }
    std::sort(seen.begin(), seen.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    const unsigned frames = static_cast<unsigned>(f - from);
    ++g_learn_round;
    char top[200] = "none";
    {
        size_t at = 0;
        for (size_t i = 0; i < seen.size() && i < 4u && at + 40 < sizeof top; ++i)
            at += static_cast<size_t>(snprintf(top + at, sizeof top - at, "%s0x%08X in %u", i ? ", " : "", seen[i].second, seen[i].first));
    }
    const bool found = !seen.empty() && seen[0].first * 10u >= frames * 7u && (seen.size() < 2u || seen[1].first * 2u < seen[0].first);
    char l[520];
    if (found)
    {
        const uint32_t crc = seen[0].second;
        const bool kept = mgpu::hostlink::tonemap_crc_save(crc);
        unsigned placed = 0u;
        {
            std::vector<uint64_t> pipes;
            {
                std::lock_guard<std::mutex> lk(g_rec_mx);
                for (const auto &p : g_pipe_crc) if (p.second[2] == crc) pipes.push_back(p.first);
            }
            for (uint64_t p : pipes) if (slot_put(g_pipe, g_pipe_n, p)) ++placed;
        }
        if (placed != 0u) mgpu::hostlink::note_hl_source();
        g_tm_found.store(true, std::memory_order_relaxed);
        snprintf(l, sizeof l, "[MGPU][LINK] THE HUD-LESS FRAME, LEARNED: the game's tone mapping is the compute shader CRC-32 0x%08X "
                 "(its steps seen in %u of %u frames; the others: %s) - %s mgpu.ini (LinkTonemapCrc), %u pipeline(s) of it watched from now "
                 "on. The HUD-less frame is taken from the next start of the game, or of the output program.",
                 crc, seen[0].first, frames, top, kept ? "kept in" : "could NOT be written into", placed);
        g_learn.store(0, std::memory_order_relaxed);
    }
    else
    {
        snprintf(l, sizeof l, "[MGPU][LINK] THE HUD-LESS FRAME, LOOKING (round %u of 3): no compute shader stands out as the tone mapping "
                 "in %u frames (the steps seen, by shader: %s).%s", g_learn_round, frames, top,
                 g_learn_round >= 3u ? " No more looking in this run." : "");
        if (g_learn_round >= 3u) g_learn.store(0, std::memory_order_relaxed);
    }
    mgpu::diag::info(l);
    g_learn_from.store(f, std::memory_order_relaxed);
}
// ---- THE UI LAYER'S FINAL PASS, LEARNED (2026-12-13) ----
// Cyberpunk 2077's update of 2026-12-11 changed the pixel shader of the pass that lays its HUD layer over the scene: the
// CRC-32 above (kUiComposite) was never seen again, and the HUD layer was not taken. So, in a game with no known way and
// once the tone mapping was looked for in vain (or not at all: the experimental search on), the step the HUD layer is
// taken at is followed: a texture of the back buffer's size, 8 bits a channel with alpha, goes from RENDER_TARGET to a
// pixel shader resource (the HUD layer done), and the first draw into the back buffer after it (the pass that reads it
// and writes the picture) - its pixel shader is counted, once a frame. The shader counted in (nearly) every frame, and no
// other half as often, is the final pass: kept in mgpu.ini (LinkUiCrc) for the next start, its pipelines watched from
// now on. Nothing of the game's is changed. At most 3 rounds of 600 frames. LinkTonemapLearn=0: none of it.
// Per list, without a lock (as g_uirt): whether it draws into the back buffer now, and its graphics pipeline bound now.
struct ul_slot { std::atomic<uint64_t> key; std::atomic<unsigned> bb; std::atomic<uint64_t> pipe; };
ul_slot g_ul_lists[1024];
std::atomic<int> g_ul{-1};             // -1 not decided yet, 0 off or done, 1 looking
std::atomic<uint64_t> g_ul_from{0};
std::atomic<uint64_t> g_ul_armed{0};   // the frame (+1) a HUD layer was made readable in; 0 = none waiting
std::atomic<uint64_t> g_ul_cmd{0};     // the list it was made readable on
unsigned g_ul_round = 0u;
std::mutex g_ul_mx;
std::unordered_map<uint32_t, learn_hit> g_ul_hits;
bool ui_learning()
{
    int l = g_ul.load(std::memory_order_relaxed);
    if (l < 0)
    {
        l = (want() && mgpu::hostlink::tonemap_learn_wanted()) ? 1 : 0;
        g_ul.store(l, std::memory_order_relaxed);
    }
    if (l == 0) return false;
    // a way of the game's own is known (a tone mapping shader, a final pass), or the tone mapping is still looked for
    return g_pipe_n.load(std::memory_order_relaxed) == 0u && g_ui_pipe_n.load(std::memory_order_relaxed) == 0u &&
           !g_tm_found.load(std::memory_order_relaxed) && mgpu::hostlink::tonemap_crc_saved() == 0u && !learning();
}
ul_slot *ul_at(uint64_t k, bool make)
{
    if (k == 0ull) return nullptr;
    const unsigned h = uirt_at(k);
    for (unsigned i = 0u; i < 16u; ++i)
    {
        ul_slot &s = g_ul_lists[(h + i) & 1023u];
        uint64_t have = s.key.load(std::memory_order_relaxed);
        if (have == 0ull && make && s.key.compare_exchange_strong(have, k, std::memory_order_relaxed)) have = k;
        if (have == k) return &s;
        if (have == 0ull) return nullptr;
    }
    if (!make) return nullptr;
    ul_slot &s = g_ul_lists[h & 1023u];
    s.bb.store(0u, std::memory_order_relaxed);
    s.pipe.store(0ull, std::memory_order_relaxed);
    s.key.store(k, std::memory_order_relaxed);
    return &s;
}
void ul_rt(reshade::api::command_list *c, reshade::api::resource_view v)
{
    if (c == nullptr || !ui_learning()) return;
    uint64_t r = 0ull;
    if (v.handle != 0)
        if (reshade::api::device *dev = c->get_device()) r = dev->get_resource_from_view(v).handle;
    // 1: the back buffer; 2: another texture of its size, not 8 bits a channel (a game whose final pass writes the picture
    // there - Star Wars Jedi: Survivor's, see g_uirt - counted only on the list the HUD layer was made readable on)
    unsigned bb = 0u;
    if (r != 0ull)
    {
        for (int i = 0; i < 4; ++i) if (r == g_bb[i].load(std::memory_order_relaxed)) bb = 1u;
        if (bb == 0u)
        {
            const unsigned fw = g_bb_w.load(std::memory_order_relaxed), fh = g_bb_h.load(std::memory_order_relaxed);
            const reshade::api::resource_desc d = c->get_device()->get_resource_desc(reshade::api::resource{ r });
            if (d.type == reshade::api::resource_type::texture_2d && d.texture.width == fw && d.texture.height == fh &&
                !ui_fmt8(static_cast<unsigned>(d.texture.format))) bb = 2u;
        }
    }
    if (ul_slot *s = ul_at(reinterpret_cast<uint64_t>(c), bb != 0u)) s->bb.store(bb, std::memory_order_relaxed);
}
void ul_pipe(reshade::api::command_list *c, uint64_t p)
{
    if (ul_slot *s = ul_at(reinterpret_cast<uint64_t>(c), true)) s->pipe.store(p, std::memory_order_relaxed);
}
void ul_reset(reshade::api::command_list *c)
{
    if (ul_slot *s = ul_at(reinterpret_cast<uint64_t>(c), false))
    {
        s->bb.store(0u, std::memory_order_relaxed);
        s->pipe.store(0ull, std::memory_order_relaxed);
    }
}
void ul_barrier(reshade::api::command_list *c, uint32_t count, const reshade::api::resource *res,
                const reshade::api::resource_usage *was_s, const reshade::api::resource_usage *now_s)
{
    const unsigned fw = g_bb_w.load(std::memory_order_relaxed), fh = g_bb_h.load(std::memory_order_relaxed);
    reshade::api::device *const dev = c->get_device();
    if (fw == 0u || fh == 0u || dev == nullptr) return;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t was = static_cast<uint32_t>(was_s[i]), now = static_cast<uint32_t>(now_s[i]);
        if ((was & static_cast<uint32_t>(reshade::api::resource_usage::render_target)) == 0u ||
            (now & static_cast<uint32_t>(reshade::api::resource_usage::shader_resource_pixel)) == 0u || res[i].handle == 0) continue;
        const reshade::api::resource_desc d = dev->get_resource_desc(res[i]);
        if (d.type != reshade::api::resource_type::texture_2d || d.texture.width != fw || d.texture.height != fh) continue;
        if (!ui_fmt8(static_cast<unsigned>(d.texture.format))) continue;
        g_ul_cmd.store(reinterpret_cast<uint64_t>(c), std::memory_order_relaxed);
        g_ul_armed.store(g_frame.load(std::memory_order_relaxed) + 1ull, std::memory_order_relaxed);
        return;
    }
}
// a draw: the first into the back buffer after a HUD layer was made readable (this frame or the one before), or the
// first on that same list into another texture of the back buffer's size
void ul_draw(reshade::api::command_list *c)
{
    const uint64_t armed = g_ul_armed.load(std::memory_order_relaxed);
    if (armed == 0ull || c == nullptr) return;
    const uint64_t now = g_frame.load(std::memory_order_relaxed);
    ul_slot *s = ul_at(reinterpret_cast<uint64_t>(c), false);
    if (s == nullptr) return;
    const unsigned bb = s->bb.load(std::memory_order_relaxed);
    if (bb == 0u || (bb == 2u && g_ul_cmd.load(std::memory_order_relaxed) != reinterpret_cast<uint64_t>(c))) return;
    uint64_t want_armed = armed;
    if (!g_ul_armed.compare_exchange_strong(want_armed, 0ull)) return;
    if (armed < now) return;   // made readable two frames ago or before (armed is that frame + 1): not this pass's
    const uint64_t p = s->pipe.load(std::memory_order_relaxed);
    uint32_t ps = 0u;
    {
        std::lock_guard<std::mutex> lk(g_rec_mx);
        auto it = g_pipe_crc.find(p);
        if (it != g_pipe_crc.end()) ps = it->second[1];
    }
    if (ps == 0u) return;
    std::lock_guard<std::mutex> lk(g_ul_mx);
    learn_hit &h = g_ul_hits[ps];
    if (h.frame != now) { h.frame = now; ++h.n; }
}
void ul_present(uint64_t f)
{
    uint64_t from = g_ul_from.load(std::memory_order_relaxed);
    if (from == 0ull) { g_ul_from.store(f, std::memory_order_relaxed); return; }
    if (f - from < 600ull) return;
    std::vector<std::pair<unsigned, uint32_t>> seen;
    {
        std::lock_guard<std::mutex> lk(g_ul_mx);
        for (const auto &h : g_ul_hits) seen.emplace_back(h.second.n, h.first);
        g_ul_hits.clear();
    }
    std::sort(seen.begin(), seen.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    const unsigned frames = static_cast<unsigned>(f - from);
    ++g_ul_round;
    char top[200] = "none";
    {
        size_t at = 0;
        for (size_t i = 0; i < seen.size() && i < 4u && at + 40 < sizeof top; ++i)
            at += static_cast<size_t>(snprintf(top + at, sizeof top - at, "%s0x%08X in %u", i ? ", " : "", seen[i].second, seen[i].first));
    }
    const bool found = !seen.empty() && seen[0].first * 10u >= frames * 7u && (seen.size() < 2u || seen[1].first * 2u < seen[0].first);
    char l[520];
    if (found)
    {
        const uint32_t crc = seen[0].second;
        const bool kept = mgpu::hostlink::ui_crc_save(crc);
        unsigned placed = 0u;
        {
            std::vector<uint64_t> pipes;
            {
                std::lock_guard<std::mutex> lk(g_rec_mx);
                for (const auto &p : g_pipe_crc) if (p.second[1] == crc) pipes.push_back(p.first);
            }
            for (uint64_t p : pipes) if (slot_put(g_ui_pipe, g_ui_pipe_n, p)) ++placed;
        }
        if (placed != 0u) mgpu::hostlink::note_hl_ui();
        snprintf(l, sizeof l, "[MGPU][LINK] THE UI LAYER, LEARNED: the game's final pass is the pixel shader CRC-32 0x%08X "
                 "(the first draw into the back buffer after the HUD layer, in %u of %u frames; the others: %s) - %s mgpu.ini (LinkUiCrc), "
                 "%u pipeline(s) of it watched from now on. The HUD layer is taken from the next start of the game, or of the output program.",
                 crc, seen[0].first, frames, top, kept ? "kept in" : "could NOT be written into", placed);
        g_ul.store(0, std::memory_order_relaxed);
    }
    else
    {
        snprintf(l, sizeof l, "[MGPU][LINK] THE UI LAYER, LOOKING (round %u of 3): no pixel shader stands out as the pass that lays "
                 "a HUD layer over the picture in %u frames (by shader: %s).%s", g_ul_round, frames, top,
                 g_ul_round >= 3u ? " No more looking in this run." : "");
        if (g_ul_round >= 3u) g_ul.store(0, std::memory_order_relaxed);
    }
    mgpu::diag::info(l);
    g_ul_from.store(f, std::memory_order_relaxed);
}
void track_rt(reshade::api::command_list *c, uint32_t count, const reshade::api::resource_view *rtvs);
void ui_take(reshade::api::command_list *cmd_list);
// THE UI LAYER, FOUND BY ITSELF: the back buffer bound as a render target, in a game with no way of its own
void ui_auto_at_rt(reshade::api::command_list *c, reshade::api::resource_view rtv)
{
    if (c == nullptr || g_ui_pipe_n.load(std::memory_order_relaxed) != 0u || !ui_auto_now()) return;
    reshade::api::device *const dev = c->get_device();
    if (dev == nullptr) return;
    const uint64_t r = rtv.handle != 0 ? dev->get_resource_from_view(rtv).handle : 0ull;
    {   // this list's target, for the draw that lays the HUD layer over (see g_uirt)
        unsigned f = 0u, fw = 0u, fh = 0u;
        if (r != 0 && mgpu::hostlink::hl_size(fw, fh))
        {
            const reshade::api::resource_desc d = dev->get_resource_desc(reshade::api::resource{ r });
            if (d.type == reshade::api::resource_type::texture_2d && d.texture.width == fw && d.texture.height == fh)
                f = static_cast<unsigned>(d.texture.format);
        }
        uirt_set(reinterpret_cast<uint64_t>(c), f);
    }
    if (r == 0) return;
    for (int i = 0; i < 4; ++i)
        if (r == g_bb[i].load(std::memory_order_relaxed)) { g_ui_bb_binds.fetch_add(1ull, std::memory_order_relaxed); ui_take(c); return; }
}
// A LIST BEGUN ANEW (2026-12-06): what the search kept for it is of its last use. Left as it was, a HUD layer made
// readable on a list that never drew it over stayed "the next draw of this list" into the frames after - the layer
// could then be taken at another pass's draw, before it was drawn. One load where there is nothing kept.
void on_reset_list(reshade::api::command_list *c)
{
    uint64_t me = reinterpret_cast<uint64_t>(c);
    if (me == 0ull) return;
    if (learning()) learn_reset(c);   // see THE TONE MAPPING SHADER, LEARNED
    if (ui_learning()) ul_reset(c);   // see THE UI LAYER'S FINAL PASS, LEARNED
    if (g_ui_pend_cmd.load(std::memory_order_relaxed) == me)
    {
        g_ui_pend_cmd.compare_exchange_strong(me, 0ull);
        me = reinterpret_cast<uint64_t>(c);
    }
    if (g_ui_pipe_n.load(std::memory_order_relaxed) == 0u && ui_auto_now()) uirt_set(me, 0u);
}
void on_bind_rts(reshade::api::command_list *c, uint32_t count, const reshade::api::resource_view *rtvs, reshade::api::resource_view dsv)
{
    track_rt(c, count, rtvs);
    ui_auto_at_rt(c, (count != 0u && rtvs != nullptr) ? rtvs[0] : reshade::api::resource_view{ 0 });
    ul_rt(c, (count != 0u && rtvs != nullptr) ? rtvs[0] : reshade::api::resource_view{ 0 });
    if (!rec_on() || rtvs == nullptr) return;
    reshade::api::device *dev = c->get_device();
    if (dev == nullptr) return;
    unsigned fw = 0u, fh = 0u;
    (void)rec_size(fw, fh);
    bool big = false;
    for (uint32_t i = 0; i < count && i < 8u && !big; ++i)
    {
        if (rtvs[i].handle == 0) continue;
        const reshade::api::resource r = dev->get_resource_from_view(rtvs[i]);
        if (r.handle == 0) continue;   // a view ReShade does not know: asking its size would crash (2026-12-06, Cyberpunk)
        const reshade::api::resource_desc d = dev->get_resource_desc(r);
        big = d.type == reshade::api::resource_type::texture_2d && d.texture.width == fw && d.texture.height == fh;
    }
    std::lock_guard<std::mutex> lk(g_rec_mx);
    const bool was = rec_big_locked(c);
    g_rec_big[reinterpret_cast<uint64_t>(c)] = big;
    if (!big && !was) return;
    std::string w = "render targets:";
    for (uint32_t i = 0; i < count && i < 8u; ++i)
        w += " " + rec_res_locked(dev, rtvs[i].handle != 0 ? dev->get_resource_from_view(rtvs[i]) : reshade::api::resource{0});
    w += " | depth " + rec_res_locked(dev, dsv.handle != 0 ? dev->get_resource_from_view(dsv) : reshade::api::resource{0});
    rec_line_locked(c, w);
}
bool on_begin_pass(reshade::api::command_list *c, uint32_t count, const reshade::api::render_pass_render_target_desc *rts,
                   const reshade::api::render_pass_depth_stencil_desc *, reshade::api::render_pass_flags)
{
    if (count != 0u && rts != nullptr) { const reshade::api::resource_view v = rts[0].view; track_rt(c, 1u, &v); ui_auto_at_rt(c, v); ul_rt(c, v); }
    if (!rec_on() || rts == nullptr) return false;
    reshade::api::device *dev = c->get_device();
    if (dev == nullptr) return false;
    std::lock_guard<std::mutex> lk(g_rec_mx);
    std::string w = "BEGIN RENDER PASS:";
    for (uint32_t i = 0; i < count && i < 8u; ++i)
        w += " " + rec_res_locked(dev, rts[i].view.handle != 0 ? dev->get_resource_from_view(rts[i].view) : reshade::api::resource{0});
    rec_line_locked(c, w);
    return false;
}
bool on_end_pass(reshade::api::command_list *c)
{
    if (!rec_on()) return false;
    std::lock_guard<std::mutex> lk(g_rec_mx);
    rec_line_locked(c, "end render pass");
    return false;
}
bool on_copy_res(reshade::api::command_list *c, reshade::api::resource src, reshade::api::resource dst)
{
    if (!rec_on() || src.handle == 0 || dst.handle == 0) return false;
    reshade::api::device *dev = c->get_device();
    if (dev == nullptr) return false;
    std::lock_guard<std::mutex> lk(g_rec_mx);
    unsigned fw = 0u, fh = 0u;
    (void)rec_size(fw, fh);
    const reshade::api::resource_desc a = dev->get_resource_desc(src), b = dev->get_resource_desc(dst);
    if (!(a.type == reshade::api::resource_type::texture_2d && a.texture.width == fw && a.texture.height == fh) &&
        !(b.type == reshade::api::resource_type::texture_2d && b.texture.width == fw && b.texture.height == fh)) return false;
    rec_line_locked(c, "copy " + rec_res_locked(dev, src) + " -> " + rec_res_locked(dev, dst));
    return false;
}
bool on_copy_tex(reshade::api::command_list *c, reshade::api::resource src, uint32_t, const reshade::api::subresource_box *,
                 reshade::api::resource dst, uint32_t, const reshade::api::subresource_box *, reshade::api::filter_mode)
{
    return on_copy_res(c, src, dst);
}
void rec_pipeline(reshade::api::command_list *c, reshade::api::pipeline_stage stages, reshade::api::pipeline p)
{
    std::array<uint32_t, 3> crc{};
    {
        std::lock_guard<std::mutex> lk(g_rec_mx);
        auto it = g_pipe_crc.find(p.handle);
        if (it != g_pipe_crc.end()) crc = it->second;
        if (crc[2] != 0u) { g_rec_cs[reinterpret_cast<uint64_t>(c)] = crc[2]; return; }   // said with the dispatch
        if (!rec_big_locked(c)) return;   // graphics pipelines only where the frame's size is drawn
        char l[200];
        snprintf(l, sizeof l, "pipeline 0x%llx (stages 0x%X): VS %08X PS %08X CS %08X", (unsigned long long)p.handle, (unsigned)stages, crc[0], crc[1], crc[2]);
        rec_line_locked(c, l);
    }
}
void rec_barrier(reshade::api::command_list *c, uint32_t count, const reshade::api::resource *res,
                 const reshade::api::resource_usage *was, const reshade::api::resource_usage *now)
{
    reshade::api::device *dev = c->get_device();
    if (dev == nullptr) return;
    unsigned fw = 0u, fh = 0u;
    if (!rec_size(fw, fh)) return;
    std::lock_guard<std::mutex> lk(g_rec_mx);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (res[i].handle == 0) continue;
        const reshade::api::resource_desc d = dev->get_resource_desc(res[i]);
        if (d.type != reshade::api::resource_type::texture_2d || d.texture.width != fw || d.texture.height != fh) continue;
        char l[80]; snprintf(l, sizeof l, " 0x%X -> 0x%X", (unsigned)was[i], (unsigned)now[i]);
        rec_line_locked(c, "barrier " + rec_res_locked(dev, res[i]) + l);
    }
}

void on_init_pipeline(reshade::api::device *, reshade::api::pipeline_layout, uint32_t count,
                      const reshade::api::pipeline_subobject *subs, reshade::api::pipeline pipeline)
{
    if (subs == nullptr || pipeline.handle == 0 || !want()) return;
    {   // every pipeline's shaders by CRC-32, for the record above
        std::array<uint32_t, 3> crc{};
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto t = subs[i].type;
            const int slot = t == reshade::api::pipeline_subobject_type::vertex_shader ? 0 :
                             (t == reshade::api::pipeline_subobject_type::pixel_shader ? 1 :
                              (t == reshade::api::pipeline_subobject_type::compute_shader ? 2 : -1));
            if (slot < 0 || subs[i].data == nullptr) continue;
            const auto *sd = static_cast<const reshade::api::shader_desc *>(subs[i].data);
            if (sd->code != nullptr && sd->code_size != 0) crc[slot] = crc32(sd->code, sd->code_size);
        }
        if (crc[0] | crc[1] | crc[2])
        {
            std::lock_guard<std::mutex> lk(g_rec_mx);
            if (g_pipe_crc.size() < 200000u) g_pipe_crc[pipeline.handle] = crc;
        }
        if (is_ui_composite(crc[1]))
        {
            const bool placed = slot_put(g_ui_pipe, g_ui_pipe_n, pipeline.handle);
            if (placed) mgpu::hostlink::note_hl_ui();
            else mgpu::diag::info("[MGPU][LINK] THE UI LAYER: 8 pipelines of the game's final pass are alive at once - this one is not watched.");
            char l[260];
            snprintf(l, sizeof l, "[MGPU][LINK] THE UI LAYER: the game's final pass (pixel shader CRC-32 0x%08X) is pipeline 0x%llx - "
                     "its HUD layer is taken there, just before it is laid over the scene.", crc[1], (unsigned long long)pipeline.handle);
            mgpu::diag::info(l);
        }
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        if (subs[i].type != reshade::api::pipeline_subobject_type::compute_shader || subs[i].data == nullptr) continue;
        const auto *d = static_cast<const reshade::api::shader_desc *>(subs[i].data);
        for (uint32_t j = 0; j < (subs[i].count != 0u ? subs[i].count : 1u); ++j)
        {
            if (d[j].code == nullptr || d[j].code_size == 0) continue;
            const uint32_t crc = crc32(d[j].code, d[j].code_size);
            if (!is_tonemap(crc)) continue;
            if (slot_put(g_pipe, g_pipe_n, pipeline.handle)) mgpu::hostlink::note_hl_source();
            else mgpu::diag::info("[MGPU][LINK] THE HUD-LESS FRAME: 8 pipelines of the game's tone mapping shader are alive at once - this one is not watched.");
            if (g_said_pipe.fetch_add(1u, std::memory_order_relaxed) < 8u)
            {
                char l[300];
                snprintf(l, sizeof l, "[MGPU][LINK] THE HUD-LESS FRAME: the game's tone mapping shader (CRC-32 0x%08X, %zu bytes) is pipeline "
                         "0x%llx - the picture it writes is taken before the HUD goes on it, from the first frame the stream is up.",
                         crc, d[j].code_size, (unsigned long long)pipeline.handle);
                mgpu::diag::info(l);
            }
        }
    }
}
void on_destroy_pipeline(reshade::api::device *, reshade::api::pipeline pipeline)
{
    if (pipeline.handle == 0) return;
    slot_clear(g_pipe, g_pipe_n, pipeline.handle);
    slot_clear(g_ui_pipe, g_ui_pipe_n, pipeline.handle);   // (2026-12-06: was kept - another pipeline at the same address was then taken for the final pass)
    if (!want()) return;
    std::lock_guard<std::mutex> lk(g_rec_mx);
    g_pipe_crc.erase(pipeline.handle);   // its shaders' CRCs with it: the address can be another pipeline's next
}
// THE UI LAYER: the HUD layer, copied on the final pass's list where its pipeline is bound (it is a pixel shader
// resource there: the pass reads it). Only a layer seen go to a shader resource this frame or the one before.
void ui_take(reshade::api::command_list *cmd_list)
{
    const uint64_t res = g_ui_res.load(std::memory_order_relaxed);
    const uint64_t seen = g_ui_seen_frame.load(std::memory_order_relaxed), now = g_frame.load(std::memory_order_relaxed);
    unsigned fw = 0u, fh = 0u;
    if (res == 0ull || now > seen + 1ull || !mgpu::hostlink::hl_size(fw, fh)) { g_ui_none.fetch_add(1ull, std::memory_order_relaxed); return; }
    reshade::api::device *const dev = cmd_list->get_device();
    if (dev == nullptr || dev->get_api() != reshade::api::device_api::d3d12) return;
    const reshade::api::resource r{ res };
    const reshade::api::resource_desc d = dev->get_resource_desc(r);
    if (d.type != reshade::api::resource_type::texture_2d || d.texture.width != fw || d.texture.height != fh) return;
    uint32_t st = g_ui_state.load(std::memory_order_relaxed);
    if (st == 0u) st = static_cast<uint32_t>(reshade::api::resource_usage::shader_resource);
    const reshade::api::resource_usage was = static_cast<reshade::api::resource_usage>(st);
    cmd_list->barrier(r, was, reshade::api::resource_usage::copy_source);
    const bool ok = mgpu::hostlink::hl_copy(reinterpret_cast<void *>(static_cast<uintptr_t>(cmd_list->get_native())),
                                            res, fw, fh, static_cast<unsigned>(d.texture.format));
    cmd_list->barrier(r, reshade::api::resource_usage::copy_source, was);
    if (ok && g_ui_taken.fetch_add(1ull, std::memory_order_relaxed) == 0ull)
    {
        char l[200];
        snprintf(l, sizeof l, "[MGPU][LINK] THE UI LAYER: the first one taken (%ux%u format %u), on the final pass's list%s.",
                 fw, fh, (unsigned)d.texture.format, g_ui_pipe_n.load(std::memory_order_relaxed) == 0u ?
                 " - FOUND BY ITSELF (experimental, LinkUiAuto=1): the output program checks how much of the frame it covers" : "");
        mgpu::diag::info(l);
    }
}
void on_bind_pipeline(reshade::api::command_list *cmd_list, reshade::api::pipeline_stage stages, reshade::api::pipeline pipeline)
{
    const int rec = g_rec.load(std::memory_order_relaxed);
    if (rec == 2 && cmd_list != nullptr) rec_pipeline(cmd_list, stages, pipeline);
    if (const unsigned un = g_ui_pipe_n.load(std::memory_order_acquire); un != 0u && cmd_list != nullptr && pipeline.handle != 0)
    {
        bool ours = false;
        for (unsigned i = 0; i < un && !ours; ++i) ours = g_ui_pipe[i].load(std::memory_order_relaxed) == pipeline.handle;
        if (ours) ui_take(cmd_list);
    }
    if (cmd_list != nullptr && pipeline.handle != 0 &&
        (static_cast<uint32_t>(stages) & static_cast<uint32_t>(reshade::api::pipeline_stage::compute_shader)) != 0u && learning())
        learn_bind(cmd_list, pipeline);   // see THE TONE MAPPING SHADER, LEARNED
    if (cmd_list != nullptr && pipeline.handle != 0 &&
        (static_cast<uint32_t>(stages) & static_cast<uint32_t>(reshade::api::pipeline_stage::pixel_shader)) != 0u && ui_learning())
        ul_pipe(cmd_list, pipeline.handle);   // see THE UI LAYER'S FINAL PASS, LEARNED
    const unsigned n = g_pipe_n.load(std::memory_order_acquire);
    if (n == 0u || cmd_list == nullptr || pipeline.handle == 0) return;
    if ((static_cast<uint32_t>(stages) & static_cast<uint32_t>(reshade::api::pipeline_stage::compute_shader)) == 0u) return;
    bool ours = false;
    for (unsigned i = 0; i < n && !ours; ++i) ours = g_pipe[i].load(std::memory_order_relaxed) == pipeline.handle;
    if (!ours) return;
    g_binds.fetch_add(1ull, std::memory_order_relaxed);
    if (rec == 1 && mgpu::hostlink::on())
    {   // the record starts here (PrintScreen asked for it)
        int one = 1;
        if (g_rec.compare_exchange_strong(one, 2))
        {
            std::lock_guard<std::mutex> lk(g_rec_mx);
            g_rec_lines.clear(); g_rec_cmd.clear(); g_rec_res.clear(); g_rec_big.clear(); g_rec_cs.clear(); g_rec_draws = 0u; g_rec_last_draw_cmd = 0;
            g_rec_lines.emplace_back("(the tone mapping shader's pipeline is bound here)");
        }
        rec_pipeline(cmd_list, stages, pipeline);
    }
    const uint64_t cmd = reinterpret_cast<uint64_t>(cmd_list);
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_mx);
    unsigned free_at = 8u;
    for (unsigned i = 0; i < 8u; ++i)
    {
        if (g_armed[i].cmd == cmd) { g_armed[i].frame = frame; g_armed[i].stage = 0u; return; }
        if (g_armed[i].cmd == 0ull && free_at == 8u) free_at = i;
    }
    if (free_at == 8u) return;
    g_armed[free_at].cmd = cmd; g_armed[free_at].frame = frame; g_armed[free_at].stage = 0u; g_armed[free_at].rt = 0ull;
    g_armed_n.fetch_add(1u, std::memory_order_release);
}
void disarm_locked(unsigned i)
{
    if (g_armed[i].cmd == 0ull) return;
    g_armed[i].cmd = 0ull;
    g_armed_n.fetch_sub(1u, std::memory_order_release);
}
void on_barrier(reshade::api::command_list *cmd_list, uint32_t count, const reshade::api::resource *resources,
                const reshade::api::resource_usage *old_states, const reshade::api::resource_usage *new_states)
{
    if (rec_on() && cmd_list != nullptr && resources != nullptr && old_states != nullptr && new_states != nullptr)
        rec_barrier(cmd_list, count, resources, old_states, new_states);
    if (cmd_list != nullptr && resources != nullptr && old_states != nullptr && new_states != nullptr && ui_watch())
    {   // THE UI LAYER: a texture of the frame's size, R8G8B8A8, going from RENDER_TARGET to a PIXEL shader resource
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t was = static_cast<uint32_t>(old_states[i]), now = static_cast<uint32_t>(new_states[i]);
            if ((was & static_cast<uint32_t>(reshade::api::resource_usage::render_target)) == 0u ||
                (now & static_cast<uint32_t>(reshade::api::resource_usage::shader_resource_pixel)) == 0u || resources[i].handle == 0) continue;
            reshade::api::device *const dev = cmd_list->get_device();
            unsigned fw = 0u, fh = 0u;
            if (dev == nullptr || !mgpu::hostlink::hl_size(fw, fh)) break;
            const reshade::api::resource_desc d = dev->get_resource_desc(resources[i]);
            const unsigned f = static_cast<unsigned>(d.texture.format);
            if (d.type != reshade::api::resource_type::texture_2d || d.texture.width != fw || d.texture.height != fh) continue;
            ui_tally(f);
            if (f != 27u && f != 28u && f != 29u && f != 87u && f != 90u && f != 91u) continue;
            g_ui_state.store(now, std::memory_order_relaxed);
            g_ui_res.store(resources[i].handle, std::memory_order_relaxed);
            g_ui_pend_cmd.store(reinterpret_cast<uint64_t>(cmd_list), std::memory_order_relaxed);
            g_ui_seen_frame.store(g_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }
    }
    if (cmd_list != nullptr && resources != nullptr && old_states != nullptr && new_states != nullptr && learning())
        learn_barrier(cmd_list, count, resources, old_states, new_states);   // see THE TONE MAPPING SHADER, LEARNED
    if (cmd_list != nullptr && resources != nullptr && old_states != nullptr && new_states != nullptr && ui_learning())
        ul_barrier(cmd_list, count, resources, old_states, new_states);   // see THE UI LAYER'S FINAL PASS, LEARNED
    if (g_armed_n.load(std::memory_order_acquire) == 0u || cmd_list == nullptr || resources == nullptr ||
        old_states == nullptr || new_states == nullptr) return;
    const uint64_t cmd = reinterpret_cast<uint64_t>(cmd_list);
    unsigned slot = 8u;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (unsigned i = 0; i < 8u; ++i) if (g_armed[i].cmd == cmd) { slot = i; break; }
    }
    if (slot == 8u) return;
    unsigned fw = 0u, fh = 0u;
    if (!mgpu::hostlink::hl_size(fw, fh)) return;   // the stream is not up: stays armed until the presents clear it
    const uint32_t ua = static_cast<uint32_t>(reshade::api::resource_usage::unordered_access);
    const uint32_t sr = static_cast<uint32_t>(reshade::api::resource_usage::shader_resource);
    reshade::api::device *const dev = cmd_list->get_device();
    if (dev == nullptr || dev->get_api() != reshade::api::device_api::d3d12) return;
    // THE TWO STEPS (from the record of 2026-12-05 23:51, Crimson Desert): the tone mapping shader writes the scene in a
    // log encoding (stage 0 -> 1: the first texture of the frame's size going from UNORDERED_ACCESS to a shader resource);
    // the game's final pass then draws the HDR10 picture into the back buffer; the HUD is drawn into a texture of its own
    // (R8G8B8A8) and laid over the back buffer last. So the picture without the HUD is the render target of this list at
    // the moment that HUD texture goes from RENDER_TARGET to a shader resource (stage 1 -> taken): the back buffer, with
    // the final pass in it and the HUD not yet on it.
    const uint32_t rtu = static_cast<uint32_t>(reshade::api::resource_usage::render_target);
    unsigned stage = 0u; uint64_t rt = 0ull;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_armed[slot].cmd != cmd) return;
        stage = g_armed[slot].stage; rt = g_armed[slot].rt;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t was = static_cast<uint32_t>(old_states[i]), now = static_cast<uint32_t>(new_states[i]);
        if ((now & sr) == 0u || (now & ua) != 0u || resources[i].handle == 0) continue;
        const bool from_ua = (was & ua) != 0u, from_rt = (was & rtu) != 0u;
        if (!(stage == 0u ? from_ua : from_rt)) continue;
        const reshade::api::resource_desc d = dev->get_resource_desc(resources[i]);
        if (d.type != reshade::api::resource_type::texture_2d) continue;
        if (d.texture.width != fw || d.texture.height != fh)
        {
            g_size_miss.fetch_add(1ull, std::memory_order_relaxed);
            continue;
        }
        if (stage == 0u)
        {   // the tone mapping's output: the next step is the HUD's texture
            g_hl_res = resources[i].handle;
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_armed[slot].cmd == cmd) g_armed[slot].stage = 1u;
            return;
        }
        // the HUD's texture is done: the render target now is the picture without it
        if (rt != 0ull && rt != resources[i].handle)
        {
            const reshade::api::resource r{ rt };
            const reshade::api::resource_desc rd = dev->get_resource_desc(r);
            if (rd.type == reshade::api::resource_type::texture_2d && rd.texture.width == fw && rd.texture.height == fh)
            {
                cmd_list->barrier(r, reshade::api::resource_usage::render_target, reshade::api::resource_usage::copy_source);
                const bool ok = mgpu::hostlink::hl_copy(reinterpret_cast<void *>(static_cast<uintptr_t>(cmd_list->get_native())),
                                                        rt, fw, fh, static_cast<unsigned>(rd.texture.format));
                cmd_list->barrier(r, reshade::api::resource_usage::copy_source, reshade::api::resource_usage::render_target);
                if (ok) g_taken.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_armed[slot].cmd == cmd) disarm_locked(slot);
        return;
    }
}
// The render target the armed list draws to now (bind_render_targets_and_depth_stencil or begin_render_pass).
void track_rt(reshade::api::command_list *c, uint32_t count, const reshade::api::resource_view *rtvs)
{
    if (c != nullptr && learning())
    {   // see THE TONE MAPPING SHADER, LEARNED
        uint64_t r = 0ull;
        if (count != 0u && rtvs != nullptr && rtvs[0].handle != 0)
            if (reshade::api::device *dev = c->get_device()) r = dev->get_resource_from_view(rtvs[0]).handle;
        learn_rt(c, r);
    }
    if (g_armed_n.load(std::memory_order_acquire) == 0u || c == nullptr) return;
    const uint64_t cmd = reinterpret_cast<uint64_t>(c);
    uint64_t res = 0ull;
    if (count != 0u && rtvs != nullptr && rtvs[0].handle != 0)
        if (reshade::api::device *dev = c->get_device()) res = dev->get_resource_from_view(rtvs[0]).handle;
    std::lock_guard<std::mutex> lk(g_mx);
    for (unsigned i = 0; i < 8u; ++i) if (g_armed[i].cmd == cmd) { g_armed[i].rt = res; return; }
}
// The game's chain presented: a list armed two presents ago that never got to the texture is let go (RenoDX: the same).
void on_game_present(reshade::api::swapchain *chain)
{
    const uint64_t f = g_frame.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (learning()) learn_present(f);   // see THE TONE MAPPING SHADER, LEARNED
    if (ui_learning()) ul_present(f);   // see THE UI LAYER'S FINAL PASS, LEARNED
    if (chain != nullptr)
    {
        const uint32_t nb = chain->get_back_buffer_count();
        for (uint32_t i = 0; i < nb && i < 4u; ++i) g_bb[i].store(chain->get_back_buffer(i).handle, std::memory_order_relaxed);
        if (nb != 0u)
            if (reshade::api::device *dev = chain->get_device())
            {
                const reshade::api::resource bb = chain->get_back_buffer(0);
                if (bb.handle != 0)
                {
                    const reshade::api::resource_desc d = dev->get_resource_desc(bb);
                    if (d.type == reshade::api::resource_type::texture_2d)
                    {
                        g_bb_w.store(d.texture.width, std::memory_order_relaxed);
                        g_bb_h.store(d.texture.height, std::memory_order_relaxed);
                    }
                }
            }
    }
    {   // the record: PrintScreen asks, the tone mapping bind starts it, this present ends and writes it
        static bool snap_was = false;
        const bool snap = (GetAsyncKeyState(VK_SNAPSHOT) & 0x8000) != 0;
        if (snap && !snap_was && want()) { int zero = 0; g_rec.compare_exchange_strong(zero, 1); }
        if (ui_auto_now() && g_ui_pipe_n.load(std::memory_order_relaxed) == 0u && (f % 1200ull) == 0ull)
        {   // THE UI LAYER, FOUND BY ITSELF: what the search saw
            static unsigned said = 0u;
            if (said < 60u)
            {
                ++said;
                std::string fm;
                for (int i = 0; i < 6; ++i)
                {
                    const unsigned ff = g_ui_fmt[i].load(std::memory_order_relaxed);
                    if (ff == 0u) break;
                    char t[48]; snprintf(t, sizeof t, " format %u x%llu", ff, g_ui_fmt_n[i].load(std::memory_order_relaxed));
                    fm += t;
                }
                char l[560];
                snprintf(l, sizeof l, "[MGPU][LINK] THE UI LAYER, FOUND BY ITSELF (experimental): back buffer bound as a render target %llu "
                         "time(s), the draw after it on its list %llu | taken %llu | nothing to take there %llu | textures of the frame's size from RENDER_TARGET to a pixel "
                         "shader resource:%s (taken are 27/28/29 R8G8B8A8, 87/90/91 B8G8R8A8).",
                         g_ui_bb_binds.load(std::memory_order_relaxed), g_ui_draw_takes.load(std::memory_order_relaxed),
                         g_ui_taken.load(std::memory_order_relaxed),
                         g_ui_none.load(std::memory_order_relaxed), fm.empty() ? " none" : fm.c_str());
                mgpu::diag::info(l);
            }
        }
        snap_was = snap;
        int two = 2;
        if (g_rec.compare_exchange_strong(two, 3))
        {
            std::vector<std::string> lines;
            {
                std::lock_guard<std::mutex> lk(g_rec_mx);
                rec_flush_draws_locked();
                lines.swap(g_rec_lines);
            }
            char h[320];
            snprintf(h, sizeof h, "[MGPU][HL-REC] one frame from the tone mapping shader's bind (or, in a game with no known way, from one present): %zu line(s). L<n> is a "
                     "command list, R<n> a resource (size, DXGI format).", lines.size());
            mgpu::diag::info(h);
            for (const std::string &l : lines) mgpu::diag::info(("[MGPU][HL-REC] " + l).c_str());
            mgpu::diag::info("[MGPU][HL-REC] end of the record.");
            g_rec.store(0, std::memory_order_relaxed);
        }
        else if ((!mgpu::hostlink::hl_source_known() ||
                  (ui_auto_now() && g_ui_pipe_n.load(std::memory_order_relaxed) == 0u && g_ui_taken.load(std::memory_order_relaxed) == 0ull)) &&
                 mgpu::hostlink::on())
        {   // a game with no known way: one whole frame, present to present (2026-12-06, Cyberpunk: its lists are
            // recorded on many threads, and its DLSS call came near the end - a record from there held 3 lines)
            int one = 1;
            if (g_rec.compare_exchange_strong(one, 2))
            {
                std::lock_guard<std::mutex> lk(g_rec_mx);
                g_rec_lines.clear(); g_rec_cmd.clear(); g_rec_res.clear(); g_rec_big.clear(); g_rec_cs.clear();
                g_rec_draws = 0u; g_rec_last_draw_cmd = 0;
                g_rec_lines.emplace_back("(the game's present - a whole frame follows, to its next present)");
            }
        }
    }
    if (g_armed_n.load(std::memory_order_acquire) == 0u) return;
    std::lock_guard<std::mutex> lk(g_mx);
    for (unsigned i = 0; i < 8u; ++i)
        if (g_armed[i].cmd != 0ull && f >= g_armed[i].frame + 2ull) disarm_locked(i);
}
}   // namespace hlfind
// In a game where no way to the HUD-less picture is known (no tone mapping shader of Crimson Desert's), PrintScreen's
// record starts at the game's DLSS call instead: everything after it to the present - the post-processing and the HUD.
void hl_rec_at_dlss()
{   // the record of a game with no known way runs present to present; the game's DLSS call is marked in it
    if (!hlfind::rec_on()) return;
    std::lock_guard<std::mutex> lk(hlfind::g_rec_mx);
    hlfind::rec_flush_draws_locked();
    if (hlfind::g_rec_lines.size() < 3000u) hlfind::g_rec_lines.emplace_back("---- the game's DLSS call is here ----");
}

// ---- MGPU Link (2026-12-05): WHERE THE POINTER GOES AT THE START (a record, nothing is changed) ----
// "When the game starts (its menu), the mouse pointer jumps to the top left corner." Nothing in this add-on or the
// output program moves the pointer, so this writes down when it happens and what stood around it: the game's thread,
// at each present of the game's chain, reads the pointer's real place (GetCursorInfo: not one of the calls ReShade
// answers for itself) and says it when the pointer lands within two pixels of the top left corner from further away.
namespace ptrwatch
{
std::atomic<int> g_restore{-1};   // PtrRestore: -1 not read yet, 0 left alone, 1 put back (the output program's panel moves it)
void set_restore(int on)
{
    g_restore.store(on != 0 ? 1 : 0, std::memory_order_relaxed);
    (void)mgpu::gpu1::ui_ini_write("PtrRestore", on != 0 ? 1 : 0);
}
void on_game_present()
{
    static POINT last{};
    static bool have = false;
    static unsigned said = 0u;
    static ULONGLONG t0 = 0ull;
    const ULONGLONG now = GetTickCount64();
    if (t0 == 0ull) t0 = now;
    CURSORINFO ci{};
    ci.cbSize = sizeof ci;
    if (!GetCursorInfo(&ci)) return;
    POINT p = ci.ptScreenPos;
    // WHEN IT IS PUT BACK (2026-12-06, second go). "Only while the link is set up" was wrong: in Crimson Desert the jump
    // came 12 s after the link was up - half a second after the game's window was first in front. So it is told by what
    // the jump looks like instead, at any time: 300 pixels or more in one step to the corner, and either nothing was
    // pressed or moved since the place before was read (then it cannot be the player's hand), or the pointer was all but
    // at rest the step before (a hand does not go from rest to that in one frame). A pointer the player moves into the
    // corner comes there in steps, or from near by: left alone.
    static POINT before{};
    static DWORD last_tick = 0u;
    const DWORD tick = GetTickCount();
    if (have && said < 30u && p.x <= 1 && p.y <= 1 && (last.x > 40 || last.y > 40))
    {
        ++said;
        const bool write = true;
        const auto far_of = [](POINT a, POINT b) {   // the larger of the two distances, across and down
            const long dx = a.x > b.x ? a.x - b.x : b.x - a.x, dy = a.y > b.y ? a.y - b.y : b.y - a.y;
            return dx > dy ? dx : dy; };
        const long jump = far_of(last, p), step = far_of(last, before);
        LASTINPUTINFO li{};
        li.cbSize = sizeof li;
        const bool idle = GetLastInputInfo(&li) != FALSE && (int)(li.dwTime - last_tick) < 0;
        const bool not_hand = jump >= 300 && (idle || step * 8 <= jump);   // true: not the player's hand
        int restore = g_restore.load(std::memory_order_relaxed);
        if (restore < 0) { restore = u26_ini_int("PtrRestore", 1, 0, 1); g_restore.store(restore, std::memory_order_relaxed); }
        RECT clip{};
        GetClipCursor(&clip);
        const HWND fg = GetForegroundWindow();
        DWORD fpid = 0;
        if (fg != nullptr) GetWindowThreadProcessId(fg, &fpid);
        char cls[80] = {};
        if (fg != nullptr) GetClassNameA(fg, cls, (int)sizeof cls);
        char l[560];
        snprintf(l, sizeof l, "[MGPU][PTR] the pointer jumped to the top left corner (%ld,%ld) from (%ld,%ld), %.1f s after this add-on's "
                 "first present | pointer %s | in front: class \"%s\" of %s | the pointer is held to (%ld,%ld)-(%ld,%ld) | the link %s, "
                 "the output program's frames %s | %ld pixels in one step, %ld the step before, %s | %s.",
                 (long)p.x, (long)p.y, (long)last.x, (long)last.y, (double)(now - t0) / 1000.0,
                 (ci.flags & CURSOR_SHOWING) ? "shown" : "hidden", cls,
                 fg == nullptr ? "nobody" : (fpid == GetCurrentProcessId() ? "the game" : "another program"),
                 (long)clip.left, (long)clip.top, (long)clip.right, (long)clip.bottom,
                 mgpu::hostlink::on() ? "on" : "not up yet", mgpu::hostlink::owns_picture() ? "on screen" : "not on screen",
                 jump, step, idle ? "no key or mouse input in between" : "there was input in between",
                 not_hand ? (restore == 0 ? "not the player's hand, but the switch is off: left alone"
                                                                            : "not the player's hand: put back")
                          : "may be the player's own move: left alone");
        if (write) mgpu::diag::info(l);
        // PUT BACK (2026-12-06): seen in Cyberpunk 2077 (as the game set up a device), in Star Wars Jedi: Survivor (the
        // very frame the game created its DLSS), and in Crimson Desert - once each, a single jump, never asked for by the
        // player. With the game in front, the pointer goes back where it was (PtrRestore=0 in mgpu.ini: left alone).
        if (restore == 1 && not_hand && fg != nullptr && fpid == GetCurrentProcessId() && SetCursorPos(last.x, last.y))
        {
            snprintf(l, sizeof l, "[MGPU][PTR] put back to (%ld,%ld) (PtrRestore=1).", (long)last.x, (long)last.y);
            if (write) mgpu::diag::info(l);
            p = last;
        }
    }
    before = have ? last : p;
    last = p; last_tick = tick; have = true;
}
}   // namespace ptrwatch

// ---- MGPU Link (2026-12-06): WHAT THE GAME'S WINDOW THREAD TAKES OUT OF ITS QUEUE (a record, nothing is changed) ----
// "In a menu, arrow keys and the wheel act as if held / still turning" - only with MGPU Link, in Cyberpunk 2077 and
// Crimson Desert. The output program's key record shows every press with its release, so this writes down what the
// game itself takes: each key, wheel and raw-input key/wheel message its window's thread removes from the queue (a
// thread hook, WH_GETMESSAGE, in this process only), with the time since the game's last present and that present's
// number. Peeks that leave the message in the queue are counted, not written. At most 4000 lines a run.
namespace inwatch
{
std::atomic<long long> g_present_qpc{0};
std::atomic<unsigned long long> g_present_n{0};
std::atomic<unsigned long long> g_peeks{0};
std::atomic<unsigned> g_lines{0};
std::atomic<unsigned long long> g_taken{0}, g_moves{0};   // every message taken out; raw mouse moves among them
HHOOK g_hook = nullptr;
long long qpf()
{
    static long long f = 0;
    if (f == 0) { LARGE_INTEGER q{}; QueryPerformanceFrequency(&q); f = q.QuadPart; }
    return f;
}
void say(const char *what, unsigned long long a, long long b, bool removed, DWORD posted)
{
    if (!removed) { g_peeks.fetch_add(1ull, std::memory_order_relaxed); return; }
    if (g_lines.fetch_add(1u, std::memory_order_relaxed) >= 4000u) return;
    LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
    const long long pq = g_present_qpc.load(std::memory_order_relaxed);
    const double since = pq != 0 ? (double)(q.QuadPart - pq) * 1000.0 / (double)qpf() : -1.0;
    char l[300];
    snprintf(l, sizeof l, "[MGPU][IN] %s %llu %lld | WAITED %ld ms in the queue | %.1f ms after present %llu | taken so far %llu (raw mouse moves %llu)",
             what, a, b, (long)(GetTickCount() - posted), since, g_present_n.load(std::memory_order_relaxed),
             g_taken.load(std::memory_order_relaxed), g_moves.load(std::memory_order_relaxed));
    mgpu::diag::info(l);
}
LRESULT CALLBACK gm_proc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && lp != 0)
    {
        const MSG *m = reinterpret_cast<const MSG *>(lp);
        const bool removed = (wp & PM_REMOVE) != 0;
        if (removed) g_taken.fetch_add(1ull, std::memory_order_relaxed);
        const DWORD t = m->time;
        switch (m->message)
        {
        case WM_KEYDOWN: case WM_SYSKEYDOWN:
            say((m->lParam & 0x40000000) ? "WM_KEYDOWN (auto-repeat) vk" : "WM_KEYDOWN vk", (unsigned long long)m->wParam, 0, removed, t); break;
        case WM_KEYUP: case WM_SYSKEYUP:
            say("WM_KEYUP vk", (unsigned long long)m->wParam, 0, removed, t); break;
        case WM_MOUSEWHEEL:
            say("WM_MOUSEWHEEL delta", 0ull, (long long)GET_WHEEL_DELTA_WPARAM(m->wParam), removed, t); break;
        case WM_INPUT:
        {
            RAWINPUT ri{}; UINT sz = sizeof ri;
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(m->lParam), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) == (UINT)-1) break;
            if (ri.header.dwType == RIM_TYPEKEYBOARD)
                say((ri.data.keyboard.Flags & RI_KEY_BREAK) ? "WM_INPUT key up vk" : "WM_INPUT key down vk",
                    (unsigned long long)ri.data.keyboard.VKey, 0, removed, t);
            else if (ri.header.dwType == RIM_TYPEMOUSE && (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL) != 0)
                say("WM_INPUT wheel delta", 0ull, (long long)(SHORT)ri.data.mouse.usButtonData, removed, t);
            else if (ri.header.dwType == RIM_TYPEMOUSE && removed)
                g_moves.fetch_add(1ull, std::memory_order_relaxed);
            break;
        }
        default: break;
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
void on_game_present(reshade::api::swapchain *chain)
{
    // OFF UNLESS ASKED FOR (2026-12-06): this was written for one fault and stayed on in the build that went out - the
    // keys a player presses, by number and time, in ReShade.log. InputRecord=1 in mgpu.ini turns it on; otherwise no
    // hook is set and nothing is written.
    static int asked = -1;
    if (asked < 0) asked = u26_ini_int("InputRecord", 0, 0, 1);
    if (asked == 0) return;
    LARGE_INTEGER q{}; QueryPerformanceCounter(&q);
    g_present_qpc.store(q.QuadPart, std::memory_order_relaxed);
    const unsigned long long pn = g_present_n.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    {   // once every 5 seconds: presents, messages taken, raw mouse moves, what waits in the queue now
        static long long t0 = 0; static unsigned long long p0 = 0, k0 = 0, m0 = 0; static unsigned said = 0u;
        if (t0 == 0) { t0 = q.QuadPart; p0 = pn; k0 = g_taken.load(); m0 = g_moves.load(); }
        else if (q.QuadPart - t0 >= 5 * qpf() && said < 240u)
        {
            ++said;
            const double sec = (double)(q.QuadPart - t0) / (double)qpf();
            const unsigned long long k = g_taken.load(), mv = g_moves.load();
            char l[260];
            snprintf(l, sizeof l, "[MGPU][IN] last %.1f s: game presents %.1f/s | messages its window thread took %.1f/s (raw mouse moves %.1f/s)",
                     sec, (double)(pn - p0) / sec, (double)(k - k0) / sec, (double)(mv - m0) / sec);
            mgpu::diag::info(l);
            t0 = q.QuadPart; p0 = pn; k0 = k; m0 = mv;
        }
    }
    static bool tried = false;
    if (tried || chain == nullptr) return;
    const HWND hwnd = static_cast<HWND>(chain->get_hwnd());
    if (hwnd == nullptr) return;
    tried = true;
    const DWORD tid = GetWindowThreadProcessId(hwnd, nullptr);
    g_hook = tid != 0 ? SetWindowsHookExW(WH_GETMESSAGE, gm_proc, nullptr, tid) : nullptr;
    char l[200];
    snprintf(l, sizeof l, "[MGPU][IN] the game's window thread %lu: %s (present thread %lu).", tid,
             g_hook != nullptr ? "its keys and wheel are written down as it takes them" : "could not be watched", GetCurrentThreadId());
    mgpu::diag::info(l);
}
void remove()
{
    if (g_hook != nullptr) { UnhookWindowsHookEx(g_hook); g_hook = nullptr; }
}
}   // namespace inwatch

static void on_present(reshade::api::command_queue *queue,
                       reshade::api::swapchain *swapchain,
                       const reshade::api::rect *, const reshade::api::rect *,
                       uint32_t, const reshade::api::rect *)
{
    // D2.0: the stall watch marks this callback and each step in it. Off: one load per scope.
    mgpu::stallwatch::scope sw_cb(mgpu::stallwatch::S_PRESENT_CB);
    if (swapchain != nullptr)
        mgpu::stallwatch::on_present(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
    // R313: the game's present cadence - one relaxed load (key absent) or one
    // relaxed increment (key on) when this is the GAME's chain. Nothing else.
    if (swapchain != nullptr)
        mgpu::strace::note_game_present(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
    // MGPU Link: the HUD-less frame's armed lists, and the pointer's record - the GAME's chain only
    if (swapchain != nullptr &&
        reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())) == g_r353_game_chain.load(std::memory_order_relaxed))
    {
        {   // LogFull=1: every line of the log again (2026-12-07, see THE FILE IS KEPT SMALL in diag.cpp); read once
            static int log_full = -1;
            if (log_full < 0) { log_full = u26_ini_int("LogFull", 0, 0, 1); mgpu::diag::set_full(log_full); }
        }
        hlfind::on_game_present(swapchain);
        ptrwatch::on_game_present();
        inwatch::on_game_present(swapchain);
    }
    // R353: a game can switch its chain to HDR after init (SetColorSpace1 at runtime); refresh the
    // recorded colour space from the game chain's presents. One getter + one relaxed store per present.
    if (swapchain != nullptr &&
        reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())) == g_r353_game_chain.load(std::memory_order_relaxed))
        r353_note_colour_space(swapchain);
    // R400 (FGGameClock): the game chain's present as a time mark for frame generation. One relaxed load with the key absent.
    if (swapchain != nullptr &&
        reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())) == g_r353_game_chain.load(std::memory_order_relaxed))
        mgpu::fg::game_present_mark();
    // DX11 probe: one load when off. The immediate context and the current
    // back buffer, as natives; the module holds no ReShade type.
    if (swapchain != nullptr && queue != nullptr && mgpu::dx11probe::on())
    {
        if (reshade::api::command_list *icl = queue->get_immediate_command_list())
            mgpu::dx11probe::on_present(
                reinterpret_cast<void *>(static_cast<uintptr_t>(icl->get_native())),
                reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_current_back_buffer().handle)));
    }
    // D1: the discovery map counts presents per chain. Off (one load) unless Discovery=1.
    if (swapchain != nullptr)
    {
        mgpu::stallwatch::scope sw(mgpu::stallwatch::S_DISCOVERY);
        mgpu::discovery::on_present(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
    }
    // D1.5a: the latency probe samples on the game chain. Off (one load) unless LatencyProbe=1.
    if (swapchain != nullptr)
    {
        mgpu::stallwatch::scope sw(mgpu::stallwatch::S_PROBE);
        mgpu::latprobe::on_present(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
        if (mgpu::hostlink::on())
        {   // MGPU Link: the on-screen display is drawn by the output program. Its switches are loaded here (the bridge
            // runtime's overlay, which loaded them, may never run) and handed on as the panel has them now.
            u26_load();
            if (g_u26_loaded.load(std::memory_order_acquire) == 1)
            {   // what the output side's panel changed since the last present: applied and written as this panel would
                unsigned set_key = 0u; int set_val = 0;
                while (mgpu::hostlink::next_setting(set_key, set_val))
                {
                    const int b = set_val != 0 ? 1 : 0;
                    switch (set_key)
                    {
                    case MGPU_LINK_SET_OSD_FPS:       u26_set("OsdFps", g_u26_fps, b); break;
                    case MGPU_LINK_SET_OSD_FRAMETIME: u26_set("OsdFrameTime", g_u26_ft, b); break;
                    case MGPU_LINK_SET_OSD_GAMEFPS:   u26_set("OsdGameFps", g_u26_game, b); break;
                    case MGPU_LINK_SET_OSD_LATENCY:   u26_set("OsdLatency", g_u26_lat, b); break;
                    case MGPU_LINK_SET_OSD_CORNER:    if (set_val >= 0 && set_val <= 3) u26_set("OsdCorner", g_u26_corner, set_val); break;
                    case MGPU_LINK_SET_OSD_SCALE:     if (set_val >= 3 && set_val <= 60) u26_set("OsdScale", g_u26_scale10, set_val); break;
                    case MGPU_LINK_SET_OWN_DLSS5:
                        mgpu::hostlink::set_own_dlss5(b != 0);
                        (void)mgpu::gpu1::ui_ini_write("OwnDlss5", b);
                        break;
                    case MGPU_LINK_SET_HUDLESS:   // the HUD-less frame: from the next start (the slot is laid out at the arm)
                        (void)mgpu::gpu1::ui_ini_write("LinkHudLess", b);
                        break;
                    case MGPU_LINK_SET_UI_AUTO:   // THE UI LAYER, FOUND BY ITSELF (experimental): from the next start
                        (void)mgpu::gpu1::ui_ini_write("LinkUiAuto", b);
                        break;
                    case MGPU_LINK_SET_LOCK_AT:   // where the game is held (FGLockAt): at once, and written for the next start
                        u40_set_at(b);
                        break;
                    case MGPU_LINK_SET_LOCK_MODE:
                        if (set_val >= 0 && set_val <= 2)
                        {
                            mgpu::hostlink::set_lock(set_val, -1);
                            (void)mgpu::gpu1::ui_ini_write("LinkFpsMode", set_val);
                        }
                        break;
                    case MGPU_LINK_SET_LOCK_FPS:
                        if (set_val >= 1000 && set_val <= 48000)
                        {
                            mgpu::hostlink::set_lock(-1, set_val);
                            (void)mgpu::gpu1::ui_ini_write_float("LinkFps", (float)set_val / 100.0f);
                        }
                        break;
                    case MGPU_LINK_SET_LOCK_AUTO: mgpu::hostlink::set_lock_auto(set_val); break;
                    case MGPU_LINK_SET_MENU_FPS: mgpu::hostlink::set_menu_fps(set_val); break;
                    case MGPU_LINK_SET_MENU_HOLD: mgpu::hostlink::set_menu_hold(set_val); break;
                    case MGPU_LINK_SET_PTR_RESTORE: ptrwatch::set_restore(b); break;   // the pointer put back: at once, and written
                    default: break;
                    }
                }
            }
            // The output side's panel is open: keys and mouse are kept from the game by the game side's ReShade, as
            // with its own panel open. Asked for anew each frame; it ends by itself when the asking stops.
            if (mgpu::hostlink::host_panel_holds_input() &&
                reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())) == g_r353_game_chain.load(std::memory_order_relaxed))
                if (auto *const rt = static_cast<reshade::api::effect_runtime *>(g_rt_game.load(std::memory_order_relaxed)))
                    rt->block_input_next_frame();
            // only at the GAME chain's present: that is the thread the game side's runtime lives on
            if (reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())) == g_r353_game_chain.load(std::memory_order_relaxed) &&
                mgpu::hostlink::take_game_panel_request())
            {   // Home at the output program while THIS side's ReShade panel is up (it was opened before the picture went
                // there): closed here, on this runtime's own thread. Nothing opens it from there any more.
                if (auto *const rt = static_cast<reshade::api::effect_runtime *>(g_rt_game.load(std::memory_order_relaxed)))
                    if (mgpu::hostlink::game_panel_open())
                        (void)rt->open_overlay(false, reshade::api::input_source::keyboard);
            }
            if (g_u26_loaded.load(std::memory_order_acquire) == 1)
                mgpu::hostlink::note_osd((g_u26_fps.load(std::memory_order_relaxed) != 0 ? 1u : 0u) | (g_u26_ft.load(std::memory_order_relaxed) != 0 ? 2u : 0u) |
                                         (g_u26_game.load(std::memory_order_relaxed) != 0 ? 4u : 0u) | (g_u26_lat.load(std::memory_order_relaxed) != 0 ? 8u : 0u),
                                         (unsigned)g_u26_corner.load(std::memory_order_relaxed), (unsigned)g_u26_scale10.load(std::memory_order_relaxed));
        }
        u26_on_present(reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));   // U26: one load unless OsdLatency=1
    }
    // D2.0: our Reflex (anchor=present sleeps here, before the game's Present). Off (one load)
    // unless OwnReflex=1.
    if (swapchain != nullptr)
        mgpu::own_reflex::on_present(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
    if (queue == nullptr) return;
    if (mgpu::t119::panel_stats()) t117_count_game_present(swapchain);   // T1.17 (PanelStats=1)
    // U7 (local build): the frame cap no longer waits HERE. This callback runs before the frame is sealed (the colour is
    // copied and the slot closed in reshade_finish_effects, after it). A wait at this point lets the game's render thread
    // go on to its next frame's DLSS call, whose vectors then land in the slot that is still open - so the colour of
    // frame N was sealed with the vectors of frame N+1 or later. Measured 2026-11-21 on Cyberpunk 2077 with dumps of two
    // frames in a row: colour moved 196 px while its vectors said 32 px the other way, and frame generation blended
    // instead of interpolating. With no wait here the same dump agrees. The cap now waits in on_finish_present, after
    // the frame has been sealed and presented.
    {
        mgpu::stallwatch::scope sw(mgpu::stallwatch::S_STREAM);
        mgpu::gpu1::stream_on_present(
            reinterpret_cast<void *>(static_cast<uintptr_t>(queue->get_native())));
    }

    // ---- R166: THE OVERLAY MIRROR APPLIES FROM PRESENT, NOT FROM EFFECTS ----
    //
    // MEASURED twice on The Blood of Dawnwalker. R158 put the apply in
    // reshade_finish_effects and R160 proved the queue was being filled - its
    // "mirror is live" line printed and the key still moved one panel. The
    // remaining link is the one R160's own text named, and the log says why in
    // a line that has been there all along:
    //
    //   [R53] TECHNIQUE LANE: BRIDGE runtime | 1 technique(s) enumerated
    //   0 of 1 techniques ENABLED
    //
    // reshade_finish_effects fires when ReShade FINISHES AN EFFECT PASS. A
    // runtime with no enabled technique has no pass to finish, so the bridge
    // runtime simply stops delivering that event - and with it the apply. This
    // is R138's rule for the third time in this file: DO NOT HANG WORK OFF THE
    // EFFECT EVENT UNLESS THE WORK IS ABOUT EFFECTS.
    //
    // present arrives whatever the effect runtime is doing, once per
    // swapchain, ON THE THREAD THAT PRESENTS IT - which is the game's render
    // thread for the game's chain and the bridge thread for the bridge's. So
    // this keeps the one property that made the deferral necessary (the call
    // lands on the runtime's own thread) and drops the dependency that broke
    // it. The runtime POINTER still comes from R160's re-latch and from
    // init_effect_runtime; only the moment of the call moved.
    if (swapchain != nullptr && (mgpu::gpu1::dcomp_explicit_off_single_display() ||
                                 (mgpu::live_panel::on() && mgpu::gpu1::dcomp_overlay_mode())))   // PanelOverPicture; key first - off never asks the mode here
    {
        reshade::api::device *pd = swapchain->get_device();
        if (pd != nullptr && pd->get_api() == reshade::api::device_api::d3d12)
        {
            mgpu::adapter::selection_result psel;
            mgpu::adapter::get_selection(psel);
            auto *pd12 = reinterpret_cast<ID3D12Device *>(pd->get_native());
            if (psel.game_luid_known && pd12 != nullptr)
            {
                const LUID pl = pd12->GetAdapterLuid();
                const bool p_is_game = (pl.LowPart == psel.game_luid.LowPart &&
                                        pl.HighPart == psel.game_luid.HighPart);

                // PanelOverPicture: the game's input is blocked while the panel is
                // drawn over the neural frame (R293 guard inside). This Present is
                // the game chain's, so the call is on that runtime's own thread.
                if (p_is_game)
                    mgpu::live_panel::block_game_input(
                        (reshade::api::effect_runtime *)g_rt_game.load(std::memory_order_relaxed));

                std::atomic<int>  &pend = p_is_game ? g_ov_pend_game : g_ov_pend_bridge;
                std::atomic<bool> &echo = p_is_game ? g_ov_echo_game : g_ov_echo_bridge;

                // PanelOverPicture: on the GPU 1 side the panel needs the runtime
                // whose swapchain IS the neural picture (no window), which is not
                // always R158's bridge slot. Off: R158's slot, as shipped.
                const bool live_mode = mgpu::live_panel::on() && mgpu::gpu1::dcomp_overlay_mode();
                void *bslot = g_rt_bridge.load(std::memory_order_relaxed);
                void *target = p_is_game ? g_rt_game.load(std::memory_order_relaxed)
                                         : (live_mode ? mgpu::live_panel::host_target(bslot) : bslot);

                auto *rt = (reshade::api::effect_runtime *)target;
                if (rt != nullptr)
                {
                    const int want = pend.exchange(-1, std::memory_order_relaxed);
                    if (want >= 0)
                    {
                        if (live_mode && !p_is_game)
                            mgpu::live_panel::note_opened_on((void *)rt, want != 0);
                        echo.store(true, std::memory_order_relaxed);
                        rt->open_overlay(want != 0,
                                         (reshade::api::input_source)g_ov_source.load(
                                             std::memory_order_relaxed));
                    }
                }
            }
        }
    }

    // R138. Log-only. Nothing below changes what the bridge does.
    if (swapchain == nullptr || g_r138_said.load(std::memory_order_relaxed)) return;
    if (g_game_fx_seen.load(std::memory_order_relaxed)) return;

    reshade::api::device *sd = swapchain->get_device();
    if (sd == nullptr || sd->get_api() != reshade::api::device_api::d3d12) return;

    mgpu::adapter::selection_result sel;
    mgpu::adapter::get_selection(sel);
    if (!sel.game_luid_known) return;

    auto *sd12 = reinterpret_cast<ID3D12Device *>(sd->get_native());
    if (sd12 == nullptr) return;
    const LUID l = sd12->GetAdapterLuid();
    if (l.LowPart != sel.game_luid.LowPart || l.HighPart != sel.game_luid.HighPart)
        return;

    const unsigned long long n =
        g_game_presents.fetch_add(1, std::memory_order_relaxed) + 1;

    // ---- R143: TELL THE SCREEN, NOT ONLY THE LOG ----
    //
    // Everything below this line writes to ReShade.log. R142 added an idle
    // screen for the missing tap so that the fault would be visible WITHOUT
    // the log - and then fed that screen from log_preset_once, which hangs off
    // reshade_finish_effects like every other depth diagnostic in this project
    // and dies with it. Removing the tap from a runtime with no other effects
    // silenced the enumeration, left the screen's tap state at "not determined
    // yet", and put the screen back on ARMING: the exact failure R142 was
    // written to end, reintroduced by R142's own plumbing.
    //
    // Reaching this line means the two early returns above have already
    // established both halves: the swapchain is the GAME's, and
    // reshade_finish_effects has never fired on it. 600 is R138's threshold
    // and AutoArm's, so the screen changes as the stream starts trying rather
    // than before there is anything to report.
    if (n >= 600) mgpu::gpu1::ui_set_game_fx_absent(true);

    // ---- R140: THE ARM-HELD REPORT, FROM A PATH THAT CANNOT GO SILENT ----
    //
    // THE DEFECT THIS FIXES IS THE LOG, NOT THE STREAM.
    //
    // Eleven runs of 007 First Light on one reporter's machine produced eleven
    // identical non-answers: no arm, and nothing saying why. The reason is
    // structural. EVERY depth diagnostic this project has - [P1.6], [R53],
    // [R63] stream arm HELD, the P9.1 frame tick, the band line - is emitted
    // from reshade_finish_effects. When the game's effect runtime never runs a
    // pass, that event never fires, and all of them go quiet together. The log
    // does not then say "depth is missing". It says NOTHING, which is
    // indistinguishable from "the add-on never loaded".
    //
    // An absence cannot be reported by the code the absence silences. So this
    // reports from on_present, which arrives whatever the effect runtime is
    // doing, and states the WHOLE chain every time rather than the one link
    // that happens to be reachable.
    //
    // Cadence, not spam: first at 600 presents (AutoArm's own threshold, so
    // the first report lands as the stream starts trying), then every 1800.
    // Stops the moment the stream is armed - a held report after the hold has
    // cleared is noise, and noise is what trains people to skip the line that
    // matters.
    if (n >= 600 && (n == 600 || (n % 1800) == 0))
    {
        mgpu::gpu1::ui_state ust{};
        mgpu::gpu1::ui_read(ust);
        if (!ust.armed)
        {
            const unsigned long long tap = mgpu::probe::depth_source();
            const unsigned long long mv  = mgpu::probe::mvec_source();
            mgpu::calibrator::table ct{};
            const bool have_tbl = mgpu::calibrator::read(ct);
            const bool fx = g_game_fx_seen.load(std::memory_order_relaxed);

            char h140[1900];
            snprintf(h140, sizeof h140,
                     "[MGPU][R140] ARM HELD at present %llu | game finish_effects seen: %s | "
                     "depth: tap=0x%llx, game's NGX table=0x%llx | mvec: probe source=0x%llx, "
                     "table=0x%llx. %s READ THE CHAIN LEFT TO RIGHT: a depth tap of 0 with "
                     "finish_effects NO means the game's ReShade runtime has never run an "
                     "effect pass, so mgpu_depth_tap.fx has never executed and nothing is "
                     "keeping a depth buffer alive - that is an install or runtime problem and "
                     "NOT the game. A depth tap of 0 with finish_effects YES means the pass "
                     "runs but ReShade has bound no depth, which is the [R63] case and usually "
                     "clears once a scene is on screen. A non-zero tap here means depth is "
                     "available and something else is holding the arm - read [R78] for the "
                     "velocity lane. This line is printed from the PRESENT path on purpose: "
                     "every other depth line in this log comes from the effect event, and when "
                     "that event is the thing that failed they all disappear together.",
                     n, fx ? "YES" : "NO",
                     tap, have_tbl ? ct.depth : 0ull,
                     mv, have_tbl ? ct.mvec : 0ull,
                     (tap == 0ull && !fx)
                         ? "ERROR 204 - THE GAME'S EFFECT RUNTIME HAS NEVER RUN, AND THAT IS "
                           "THE FAULT. Same code as the bridge window is showing. [R138] above "
                           "states it once with what to check, and "
                           "github.com/maohgad-web/Neural-coprocessor/issues if that does not "
                           "resolve it."
                         : ((tap == 0ull)
                                ? "The effect pass runs; ReShade has no depth bound yet."
                                : "Depth is available - the hold is elsewhere."));
            mgpu::diag::error(h140);
        }
    }

    if (n < 600) return;
    if (g_r138_said.exchange(true, std::memory_order_relaxed)) return;

    char l138[1500];
    snprintf(l138, sizeof l138,
             "[MGPU][R138] THE GAME'S EFFECT RUNTIME HAS NEVER RUN AN EFFECT PASS - %llu "
             "presents on the game's swapchain and not one reshade_finish_effects event. "
             "THIS IS WHY NOTHING ELSE IS IN THIS LOG. The preset probe, the frame tick and "
             "mgpu_depth_tap.fx all run from that event, so with Depth=1 the stream will "
             "wait forever for a depth buffer that nothing is keeping alive, and it will do "
             "it without an error because there is no failure - there is an absence. WHAT TO "
             "CHECK, in order: (1) does the [MGPU][P1.6] GAME line appear anywhere above - if "
             "only BRIDGE appears, the effects loaded on the wrong runtime; (2) the game's "
             "ReShade.ini [GENERAL] EffectSearchPaths, which must point at the folder holding "
             "mgpu_depth_tap.fx; (3) whether ReShade compiled the effects at all, and how "
             "many - a BRIDGE line reading '0 of N' with no GAME line means all N went to the "
             "bridge. Measured on 007 First Light, 2026-09-15: 14 effects compiled, all of "
             "them enumerated by the BRIDGE runtime, none by the game's. IF THAT DOES NOT "
             "RESOLVE IT: github.com/maohgad-web/Neural-coprocessor/issues - attach this file.",
             n);
    mgpu::diag::error(l138);
}

static void on_reshade_finish_effects(reshade::api::effect_runtime *runtime,
                                      reshade::api::command_list *cmd_list,
                                      reshade::api::resource_view rtv,
                                      reshade::api::resource_view rtv_srgb)
{
    (void)rtv_srgb;
    if (runtime == nullptr || cmd_list == nullptr) return;

    reshade::api::device *dev = runtime->get_device();

    // R138. This event firing at all is the fact the R138 line reports the
    // absence of. Set unconditionally and cheaply; the game/bridge split below
    // refines it, but any finish_effects at all means the runtime is alive.
    g_game_fx_seen.store(true, std::memory_order_relaxed);

    // P12.2/R63. Hoisted, because the depth barrier below is only legal on the
    // GAME runtime's command list while the stream call sits outside the block
    // that knows which runtime this is. Issuing a transition for a GPU 0
    // resource on the bridge runtime's GPU 1 list is not a subtle error.
    bool rt_is_game = false;
    if (dev == nullptr) return;

    // 2026-10-06, Rise of the Tomb Raider in DX11 (DX11_CONTRACT_LEDGER.md
    // section 6): everything below hands D3D12 natives to the capture, the
    // stream and the probe. stream_on_finish_effects casts the queue native
    // to ID3D12CommandQueue and calls GetDevice on it once per process for
    // the Reflex residue clear; on a D3D11 runtime that native is an
    // ID3D11DeviceContext, whose same vtable slot is VSSetConstantBuffers.
    // That was the crash on every DX11 title at the first finish_effects,
    // whatever the ini. A non-D3D12 runtime has nothing for this handler -
    // except the R227 DX11 producer, which takes the D3D11 natives and feeds
    // the existing producer on its own D3D12 device (see dx11_producer.hpp).
    if (dev->get_api() != reshade::api::device_api::d3d12)
    {
        if (dev->get_api() == reshade::api::device_api::d3d11 && mgpu::dx11producer::on())
        {
            // The depth tap, resolved the same way as on D3D12 (R63): the
            // probe reads MGPU_DepthOutTex through ReShade's API, which is
            // API-neutral, and publishes the native handle - an
            // ID3D11Texture2D here.
            mgpu::probe::note_effects(runtime, cmd_list);
            // R238: the calibrator's frame counter is what hook_evaluate11's
            // once-per-frame copy filter compares against; the D3D12 branch
            // advances it below and this branch never reached that line, so
            // every evaluate after the first was skipped (TR-14: vectors=1).
            mgpu::calibrator::note_frame();
            mgpu::mvec_census::note_frame();   // R253
            const unsigned long long depth11 = mgpu::probe::depth_source();
            mgpu::gpu1::ui_set_tap_state(mgpu::probe::tap_state());
            mgpu::gpu1::ui_set_game_fx_absent(false);
            const reshade::api::resource res11 = dev->get_resource_from_view(rtv);
            reshade::api::command_queue *q11 = runtime->get_command_queue();
            reshade::api::command_list *icl = (q11 != nullptr) ? q11->get_immediate_command_list() : nullptr;
            // R254: the tap. The census's candidate for THIS frame goes to the
            // producer through the same entry the calibrator feeds on a
            // contract title; a frame with no bound target feeds nothing and
            // the producer's absent/hold logic reads it as "no vectors".
            // R278d: the learning turned the tap on at arm (D3D11: one atomic load per frame when off).
            if (!mgpu::mvec_census::tap_on() && mgpu::gpu1::mvec_tap_live() != 0) mgpu::mvec_census::tap_enable_live();
            if (icl != nullptr && mgpu::mvec_census::tap_on())
            {
                unsigned tw = 0, th = 0, tf = 0; unsigned long long fb = 0, ft = 0;
                const unsigned long long tap = mgpu::mvec_census::tap_candidate(&tw, &th, &tf, &fb, &ft);
                static unsigned long long s_tap_said = 0;
                if (tap != 0)
                {
                    if (s_tap_said != tap)
                    {
                        s_tap_said = tap;
                        char tl[300];
                        snprintf(tl, sizeof tl,
                                 "[MGPU][R254] MVEC TAP: feeding the game's target 0x%016llX %ux%u (format %u) to the "
                                 "producer - bound in %llu of %llu frames so far. Vectors from here on are the game's own.",
                                 tap, tw, th, tf, fb, ft);
                        mgpu::diag::info(tl);
                    }
                    mgpu::dx11producer::on_mvec(
                        reinterpret_cast<void *>(static_cast<uintptr_t>(icl->get_native())),
                        reinterpret_cast<void *>(static_cast<uintptr_t>(tap)));
                }
            }
            if (res11.handle != 0 && icl != nullptr)
                mgpu::dx11producer::on_finish_effects(
                    reinterpret_cast<void *>(static_cast<uintptr_t>(icl->get_native())),
                    reinterpret_cast<void *>(static_cast<uintptr_t>(res11.handle)),
                    reinterpret_cast<void *>(static_cast<uintptr_t>(depth11)));
        }
        return;
    }

    // P1.6. Which runtime is this? The same LUID comparison on_destroy_device
    // already makes. Log-only and one-shot per side; nothing below changes
    // behaviour, and the adapter filtering that actually gates the capture and
    // stream paths still happens inside gpu1_context where the game's LUID
    // lives. Placed here rather than at stream arm on purpose: the preset is
    // painting frames from the moment the runtime exists, which is long before
    // anything is armed, so the record has to start there too.
    {
        static preset_probe game_probe, bridge_probe;
        mgpu::adapter::selection_result sel;
        mgpu::adapter::get_selection(sel);
        if (sel.game_luid_known && dev->get_api() == reshade::api::device_api::d3d12)
        {
            if (auto *dev12 = reinterpret_cast<ID3D12Device *>(dev->get_native()))
            {
                const LUID luid = dev12->GetAdapterLuid();
                const bool is_game = (luid.LowPart == sel.game_luid.LowPart &&
                                      luid.HighPart == sel.game_luid.HighPart);
                log_preset_once(runtime, is_game ? "GAME" : "BRIDGE",
                                is_game ? game_probe : bridge_probe);
                // P9.1. The probe's frame tick and its periodic dump. Placed
                // here because this is the one spot that already knows which
                // runtime it is on, and the probe counts the GAME's frames -
                // the bridge runtime presents on its own schedule and counting
                // both would make the ns/frame figure meaningless.
                // P11.0 (R48). note_effects FIRST: it only stores the
                // runtime pointer, and dump() - which note_frame may call on
                // this very line - is what enumerates through it. Reversed,
                // the first dump of the process would have no runtime and the
                // semantic lane would report NOT RUN for one window.
                if (is_game)
                {
                    rt_is_game = true;
                    mgpu::probe::note_effects(runtime, cmd_list);
                    mgpu::probe::note_frame();
                    // R101. Same tick, same runtime, same reason: the tap's
                    // ns/frame figure has to be against the GAME's frames.
                    mgpu::calibrator::note_frame();
                    if (mgpu::altngx::pending()) mgpu::altngx::try_install();   // R377: NgxHook absent = one relaxed load
                    if (mgpu::slcam::on()) mgpu::slcam::tick();                 // R379: FGCamera absent = one relaxed load
                    // the game's own Streamline tags (is a HUD-less colour among them?), written to the log; reads only. Only where
                    // no other way to the HUD-less picture is known (not in Crimson Desert, where that is settled).
                    if (mgpu::slcam::on() && hlfind::want() && !mgpu::hostlink::hl_source_known()) mgpu::sltags::link_tick();
                    if (mgpu::altffx::pending()) mgpu::altffx::try_install();   // R381: FfxHook absent = one relaxed load

                    // ---- R103: HAND THE TRANSPORT THE GAME'S OWN HANDLE ----
                    //
                    // Only when the calibrator actually has one. read()
                    // returns false until something has been captured, and
                    // KEY_MVEC is only set when the Get succeeded, so a title
                    // where the calibrator never resolved falls through to the
                    // barrier probe's pick with no branch of its own.
                    //
                    // Calib=0 is the off switch: no calibrator, no table, no
                    // override, and this build behaves exactly like R99.
                    {
                        // R300c (Dom's R220; SLTagsMvec=1 only, needs SLTags). Streamline's own ResourceTag
                        // declaration outranks the calibrator table and the lateral ranking when SLT1 has
                        // one. This changes RESOURCE IDENTITY only; the barrier / R118 triggers still decide
                        // WHEN a copy is made. Key absent, or no tag seen yet: the live R103 path below.
                        const unsigned long long tagged_mv =
                            mgpu::t119::sltags_mvec() ? mgpu::sltags::mvec_handle() : 0ull;
                        if (tagged_mv != 0ull)
                        {
                            mgpu::probe::set_mvec_override(tagged_mv);
                            static unsigned long long r308_said = 0ull;
                            if (r308_said != tagged_mv)
                            {
                                r308_said = tagged_mv;
                                char r308[512];
                                snprintf(r308, sizeof r308,
                                    "[MGPU][R300c] TAGGED MVEC SOURCE ACTIVE: Streamline declared 0x%llx; this "
                                    "handle now overrides the calibrator / ranked source selection "
                                    "(SLTagsMvec=1). Copy timing is unchanged (barrier / R118).",
                                    tagged_mv);
                                mgpu::diag::info(r308);
                            }
                        }
                        else
                        {
                            mgpu::calibrator::table ct;
                            if (mgpu::calibrator::read(ct) &&
                                (ct.have & mgpu::calibrator::KEY_MVEC) != 0u)
                                mgpu::probe::set_mvec_override(ct.mvec);
                        }
                    }
                    // R315 (MVecBarrierSource=1 only): the probe's fire count to gpu1 for its [R315] line.
                    if (mgpu::probe::mvec_barrier_source() != 0)
                        mgpu::gpu1::r315_note(mgpu::probe::mvec_barrier_source(), mgpu::probe::mvec_barrier_source_fires());
                    // ---- R312 (DepthTransport >= 2): push the tap's geometry, once per launch ----
                    //
                    // The tap's .fx reads MGPU_DEPTH_FORMAT / _WIDTH / _HEIGHT with defaults equal to
                    // today's (R32F at BUFFER size). 2: the format alone, pushed on the first game frame.
                    // 3 / 4: the render size, pushed once the calibrator's table carries it (the game's
                    // own DLSS has run). ReShade reloads the effect once; the arm holds for depth until
                    // the tap's resource is the pushed geometry (gpu1_context, r312_set_target).
                    // Key absent (1): this block is three loads and nothing else.
                    {
                        static bool r312_done = false;
                        const int r312 = r312_done ? 1 : mgpu::gpu1::depth_transport();
                        // R342a (E8): the pushed definitions persist in ReShadePreset.ini across launches, so
                        // a launch with DepthTransport absent / 1 after a run at 2-4 kept the tap at the OLD
                        // geometry while this add-on expected the full frame. Once per launch: if any
                        // MGPU_DEPTH_* definition is present, push the .fx defaults back (R32F, BUFFER size)
                        // - one reload, as R312's own push is. Nothing present: nothing pushed.
                        static bool r342_checked = false;
                        if (!r342_checked && !r312_done && r312 == 1)   // the KEY value: r312 reads 1 only before any push here
                        {
                            r342_checked = true;
                            // R342a2 (finding #1, suite run A-K1): the push-back itself leaves the three definitions in
                            // ReShadePreset.ini AT their default values, so a presence test fired and reloaded the effect
                            // on every later launch. Push only when a definition is present AND differs from its default.
                            auto stale = [&](const char *name, const char *def) -> bool
                            {
                                char cur[64]; size_t cn = sizeof cur;
                                if (!runtime->get_preprocessor_definition_for_effect("mgpu_depth_tap.fx", name, cur, &cn)) return false;
                                cur[sizeof cur - 1] = 0;
                                return strcmp(cur, def) != 0;
                            };
                            const bool any = stale("MGPU_DEPTH_WIDTH", "BUFFER_WIDTH") ||
                                             stale("MGPU_DEPTH_HEIGHT", "BUFFER_HEIGHT") ||
                                             stale("MGPU_DEPTH_FORMAT", "R32F");
                            if (any)
                            {
                                runtime->set_preprocessor_definition_for_effect("mgpu_depth_tap.fx", "MGPU_DEPTH_FORMAT", "R32F");
                                runtime->set_preprocessor_definition_for_effect("mgpu_depth_tap.fx", "MGPU_DEPTH_WIDTH", "BUFFER_WIDTH");
                                runtime->set_preprocessor_definition_for_effect("mgpu_depth_tap.fx", "MGPU_DEPTH_HEIGHT", "BUFFER_HEIGHT");
                                mgpu::diag::info("[MGPU][R342] DEPTH LANE: DepthTransport is absent / 1 but mgpu_depth_tap.fx still carried MGPU_DEPTH_* "
                                                 "definitions from an earlier launch at 2-4 - the defaults (R32F at the buffer size) are pushed back; "
                                                 "the effect reloads once (E8).");
                            }
                        }
                        if (r312 >= 2)
                        {
                            const bool want_size = (r312 >= 3);
                            const bool want_half = (r312 == 2 || r312 == 4);
                            unsigned rw = 0, rh = 0;
                            bool ready = !want_size;
                            if (want_size)
                            {
                                mgpu::calibrator::table rt_t;
                                // MGPU Link (2026-12-03): the size a game RENDERS at is the subrect of its DLSS call, which
                                // comes with the first evaluate; Width/Height are what the feature was created for. Crimson
                                // Desert creates at 2227x1253 (DLSS Balanced as NGX suggests it) and renders 2272x1280. A tap
                                // of the created size resamples the depth by 2% with a filter: every silhouette gets depths
                                // between the thing in front and what is behind it, and frame generation on the output side
                                // ghosts around moving outlines more than the game's own (which is given the depth as rendered).
                                // So the push waits for the first evaluate (up to 120 presents) and takes the subrect.
                                static unsigned r312_patience = 0u;
                                const bool rt_ok = mgpu::calibrator::read(rt_t);
                                const bool sub_ok = rt_ok && rt_t.sub_w != 0u && rt_t.sub_h != 0u;
                                if (rt_ok && rt_t.render_w != 0u && rt_t.render_h != 0u)
                                {
                                    if (sub_ok || ++r312_patience > 120u) { rw = rt_t.render_w; rh = rt_t.render_h; ready = true; }
                                }
                                else if (sub_ok)
                                { rw = rt_t.sub_w; rh = rt_t.sub_h; ready = true; }
                                // R327 (E13): KCD2 fills Width/Height and OutWidth/OutHeight the other way round
                                // (2560x1440 / 1485x835). A render size LARGER than the output is not a thing an
                                // upscaler means, so in that one case the vector subrect (what the game rendered
                                // into) is the render size. Every other table (equal, below, dynamic resolution,
                                // DLAA, FG) reads exactly as before.
                                if (ready && rt_t.display_w != 0u && rt_t.display_h != 0u &&
                                    rw > rt_t.display_w && rh > rt_t.display_h &&
                                    rt_t.sub_w != 0u && rt_t.sub_h != 0u && rt_t.sub_w <= rt_t.display_w && rt_t.sub_h <= rt_t.display_h)
                                {
                                    char sw[220];
                                    snprintf(sw, sizeof sw, "[MGPU][R327] the table's render size %ux%u is larger than its output %ux%u (swapped fields): "
                                                            "the vector subrect %ux%u is taken as the render size.", rw, rh, rt_t.display_w, rt_t.display_h, rt_t.sub_w, rt_t.sub_h);
                                    mgpu::diag::info(sw);
                                    rw = rt_t.sub_w; rh = rt_t.sub_h;
                                }
                                if (ready && sub_ok && (rt_t.sub_w != rw || rt_t.sub_h != rh) &&
                                    (rt_t.display_w == 0u || (rt_t.sub_w <= rt_t.display_w && rt_t.sub_h <= rt_t.display_h)))
                                {
                                    char sw[260];
                                    snprintf(sw, sizeof sw, "[MGPU][R312] DEPTH LANE: the game's DLSS call reads a %ux%u area (its subrect) while the "
                                                            "feature was created for %ux%u: the area is what the game renders, and the depth tap "
                                                            "takes that size (no resampling of depth or vectors).",
                                             rt_t.sub_w, rt_t.sub_h, rw, rh);
                                    mgpu::diag::info(sw);
                                    rw = rt_t.sub_w; rh = rt_t.sub_h;
                                }
                            }
                            if (ready)
                            {
                                r312_done = true;
                                char wv[16], hv[16];
                                if (want_half) runtime->set_preprocessor_definition_for_effect("mgpu_depth_tap.fx", "MGPU_DEPTH_FORMAT", "R16F");
                                if (want_size)
                                {
                                    snprintf(wv, sizeof wv, "%u", rw); snprintf(hv, sizeof hv, "%u", rh);
                                    runtime->set_preprocessor_definition_for_effect("mgpu_depth_tap.fx", "MGPU_DEPTH_WIDTH", wv);
                                    runtime->set_preprocessor_definition_for_effect("mgpu_depth_tap.fx", "MGPU_DEPTH_HEIGHT", hv);
                                }
                                mgpu::gpu1::r312_set_target(want_size ? rw : 0u, want_size ? rh : 0u,
                                                            want_half ? (unsigned)DXGI_FORMAT_R16_FLOAT : 0u);
                                char r312l[360];
                                snprintf(r312l, sizeof r312l,
                                         "[MGPU][R312] DEPTH LANE: DepthTransport=%d - pushed %s%s%s into mgpu_depth_tap.fx (the effect "
                                         "reloads once). The arm holds for depth until the tap's resource matches.",
                                         r312, want_half ? "MGPU_DEPTH_FORMAT=R16F" : "",
                                         (want_half && want_size) ? ", " : "",
                                         want_size ? "the render size (MGPU_DEPTH_WIDTH/HEIGHT from the game's own DLSS table)" : "");
                                mgpu::diag::info(r312l);
                            }
                        }
                    }
                }
            }
        }
    }

    // ---- R160: RE-LATCH THIS RUNTIME'S IDENTITY, EVERY FRAME ----
    //
    // MEASURED, The Blood of Dawnwalker 2026-09-17: the global overlay key
    // worked repeatedly BEFORE the stream armed and never again after. The log
    // says why in one line -
    //
    //   [P4.0] stream REQUESTED
    //   Recreated runtime environment on runtime ...22E0 ('ReShade2.ini')
    //   [P5.0] the bridge window is now showing the NEURAL OUTPUT
    //
    // - the bridge's effect runtime is RECREATED at arm. R158 got its runtime
    // pointers from init_effect_runtime and cleared them on
    // destroy_effect_runtime, so the destroy half fired, the pointer went
    // null, and the mirror hit its "both runtimes must be known" guard for the
    // rest of the session. Silently, because nothing logged it.
    //
    // THE LESSON IS THE ONE THIS FILE KEEPS RELEARNING: do not hold state that
    // depends on a lifecycle event firing in pairs. This handler already knows
    // which runtime it is on, it runs every frame, and a runtime that is
    // running effects is a runtime that is alive - so identity is re-asserted
    // here from a fact rather than remembered from an event. A destroy and
    // recreate now repairs itself on the next frame the runtime draws, whether
    // or not init_effect_runtime fires. init_effect_runtime is KEPT because it
    // is the only thing that names a runtime which never runs effects at all
    // (R138's case); it is now the optimisation and this is the source of
    // truth, which is the correct way round.
    {
        std::atomic<void *> &slot = rt_is_game ? g_rt_game : g_rt_bridge;
        if (slot.load(std::memory_order_relaxed) != (void *)runtime)
            slot.store(runtime, std::memory_order_relaxed);
    }

    // R166. THE APPLY THAT USED TO BE HERE HAS MOVED TO on_present, and this
    // note is so nobody moves it back. This event does not arrive on a runtime
    // with no enabled technique, which is exactly the bridge runtime's normal
    // state - measured as "0 of 1 techniques ENABLED" on every title so far.
    // The identity re-latch above stays here, because a runtime running
    // effects is the only cheap PROOF that a pointer is live.

    // The resource behind the view, not the view: the copy source has to be
    // the texture. Adapter filtering happens inside gpu1_context, which is
    // where the game's LUID already lives.
    const reshade::api::resource res = dev->get_resource_from_view(rtv);
    if (res.handle == 0) return;

    // P2.0: the game's immediate queue. effect_runtime declares
    // `virtual command_queue *get_command_queue() = 0;` - it is the queue
    // ReShade itself submits the list above on, which is exactly the queue our
    // copies will be executed on, and therefore the only queue a signal placed
    // behind them can be ordered against. A null queue is not fatal: the
    // capture path falls back to the P1.5 frame counter and says so.
    reshade::api::command_queue *q = runtime->get_command_queue();
    void *q_native = (q != nullptr)
                       ? reinterpret_cast<void *>(static_cast<uintptr_t>(q->get_native()))
                       : nullptr;

    mgpu::gpu1::capture_on_finish_effects(
        reinterpret_cast<void *>(runtime),
        reinterpret_cast<void *>(static_cast<uintptr_t>(cmd_list->get_native())),
        q_native,
        static_cast<unsigned long long>(res.handle));

    // P4.0 rides the same event. Both paths are inert until requested and are
    // independent by construction, so neither can leave the other half-armed.
    //
    // ---- R63: THE DEPTH TRANSITION IS ISSUED HERE, NOT IN gpu1_context ----
    //
    // Two reasons, and the second is the real one.
    //
    // 1. gpu1_context holds no ReShade types, by a design rule older than this
    //    milestone, and ReShade's barrier is a ReShade type.
    // 2. R56 proved that RESHADE'S OWN MAPPING of shader_resource is the
    //    correct transition for a resource ReShade owns - 1080 copies, no
    //    device loss, on a rig with no debug layer to catch a wrong one.
    //    P10.3 already spent a device guessing a raw D3D12 state for a
    //    resource this project did not create. This does not guess.
    //
    // The colour copy inside stream_on_finish_effects transitions the game's
    // own back buffer and stays raw D3D12. The two are different cases and are
    // deliberately not written the same way.
    //
    // Barrier, record, barrier back - all on one list, in order. A handle of 0
    // means ReShade has no depth this frame, and then nothing at all is issued.
    unsigned long long depth_h = rt_is_game ? mgpu::probe::depth_source() : 0ull;

    // R145. The idle screen's copy of the tap state, refreshed from the value
    // depth_source() has just maintained. GAME runtime only - the bridge
    // runtime has no depth to tap and its tap state is not a fault. An int
    // read and a relaxed store; tech_scan's own cost is throttled to one
    // enumeration every 300 frames and is unchanged by this.
    if (rt_is_game) mgpu::gpu1::ui_set_tap_state(mgpu::probe::tap_state());

    // R149. This handler running AT ALL, on the game's runtime, is proof that
    // the game's effect runtime runs effects - which is the exact claim
    // ui_set_game_fx_absent makes. Clear it here rather than trusting the
    // 600-present threshold to have been right: a slow first compile can cross
    // that threshold on a run that is about to work perfectly.
    if (rt_is_game) mgpu::gpu1::ui_set_game_fx_absent(false);

    // ---- R139: THE ENGINE'S OWN DEPTH, BESIDE THE ONE WE USE ----
    //
    // Depth today comes from ONE route and it is the fragile one: an effect's
    // output texture, MGPU_DepthOutTex, which exists only if the game's
    // ReShade runtime loaded effects, compiled the tap, enabled its technique,
    // raised finish_effects, and had ReShade's own generic-depth heuristic
    // pick something sensible to feed it. Six links we do not control, and the
    // issue 15 reporter breaks at the first one - see R138.
    //
    // The engine, meanwhile, HANDS NGX ITS DEPTH BY POINTER on every DLSS
    // evaluate, and the calibrator has been capturing it all along: the
    // [R101] line prints it as "THE GAME'S OWN TABLE: ... depth=0x...". That
    // is a declaration rather than a guess, and it is the same shape as the
    // R103 route that solved the velocity address.
    //
    // THIS LINE COPIES NOTHING AND CHANGES NOTHING. It exists to answer the
    // one question the transport work depends on: IS THE ENGINE'S DECLARED
    // DEPTH THE SAME RESOURCE THE TAP HAS BEEN GIVING US?
    //
    //   SAME  - an evaluate-time route can reuse the depth slot exactly as the
    //           arm already sized it, and lands outside the ring entirely.
    //   NOT   - the slot is sized at arm from the tap's extent and format, so
    //           the size guard in the copy path would reject every frame, and
    //           making the route work means changing what the ARM sizes from.
    //           That is ring work and it is not a hotfix.
    //
    // Said once, and again whenever either side changes, so a resolution
    // change or a re-resolve is visible rather than averaged away.
    if (rt_is_game)
    {
        static unsigned long long said_tap = ~0ull, said_tbl = ~0ull;
        mgpu::calibrator::table ct{};
        const bool have_tbl = mgpu::calibrator::read(ct);
        const unsigned long long tbl = have_tbl ? ct.depth : 0ull;
        const bool changed = (tbl != said_tbl || depth_h != said_tap);

        // ---- R188: RATE LIMIT. MEASURED 2026-09-20 ----
        //
        // "Said once, and again whenever either side changes" was written for a
        // title that changes it rarely. Starfield changes the declared depth
        // pointer about 27 TIMES A SECOND: one 11-minute capture is 17,703
        // R139 lines out of 20,699 - 86% of the log is this one line. On a 4K
        // rig with more transitions it is worse, and a log a tester cannot
        // read is a log that does not come back.
        //
        // The full line still fires for the FIRST FEW changes, because the
        // first ones are the informative ones - they say whether the tap and
        // the engine's declared depth are the same resource at all. After that
        // it collapses to a count, carried on the periodic line below, which
        // is the same information at 1% of the volume.
        //
        // NOT a filter on the CONDITION - the comparison is unchanged and
        // every change is still counted. Only the printing is limited.
        static unsigned long long r139_changes = 0ull;
        static unsigned long long r139_said = 0ull;
        static unsigned long long r139_last_report_ms = 0ull;
        const unsigned long long R139_FULL_LINES = 6ull;
        const unsigned long long R139_REPORT_MS  = 30000ull;

        if (changed) ++r139_changes;

        if (changed && r139_said >= R139_FULL_LINES)
        {
            said_tbl = tbl; said_tap = depth_h;
            const unsigned long long now139 = GetTickCount64();
            if (r139_last_report_ms == 0ull) r139_last_report_ms = now139;
            else if (now139 - r139_last_report_ms >= R139_REPORT_MS)
            {
                r139_last_report_ms = now139;
                char p139[700];
                snprintf(p139, sizeof p139,
                         "[MGPU][R188] DEPTH SOURCE CHURN: the declared depth pointer has changed "
                         "%llu time(s) this run - currently tap 0x%llx | table 0x%llx | SAME: %s. "
                         "The full [R139] line is printed for the first %llu changes and then "
                         "collapsed to this one, because on a title that rotates depth buffers "
                         "every frame it was 86%% of the log. THE COUNT IS COMPLETE; only the "
                         "printing is limited. A count in the thousands is NORMAL on such a "
                         "title and is not a fault - what matters is the SAME answer above.",
                         r139_changes, depth_h, tbl,
                         (have_tbl && tbl != 0ull && tbl == depth_h) ? "YES" : "NO",
                         R139_FULL_LINES);
                mgpu::diag::info(p139);
            }
        }
        else if (changed)
        {
            ++r139_said;
            said_tbl = tbl; said_tap = depth_h;
            char d139[1400];
            snprintf(d139, sizeof d139,
                     "[MGPU][R139] DEPTH SOURCES: tap MGPU_DepthOutTex -> 0x%llx | game's own "
                     "NGX table depth -> 0x%llx | SAME RESOURCE: %s. WHY THIS LINE EXISTS: the "
                     "tap is the only route depth has, and it needs the game's ReShade runtime "
                     "to have loaded effects at all - which is exactly what fails on some "
                     "installs (see R138). The engine declares its depth to NGX on every "
                     "evaluate and the calibrator already reads it. SAME means an evaluate-time "
                     "depth route can reuse the slot as the arm already sized it. DIFFERENT "
                     "means the arm would have to be sized from the table instead, which is "
                     "transport work rather than a fallback. A table depth of 0 means this "
                     "title created no DLSS feature this run, so there is no declaration to "
                     "read and the tap is the only route available here.",
                     depth_h, tbl,
                     (tbl != 0ull && tbl == depth_h) ? "yes"
                         : (tbl == 0ull ? "no table" : "NO"));
            mgpu::diag::info(d139);
        }
    }

    const reshade::api::resource depth_res = { depth_h };

    if (depth_h != 0)
        cmd_list->barrier(depth_res, reshade::api::resource_usage::shader_resource,
                                     reshade::api::resource_usage::copy_source);

    // ---- R78: the velocity buffer, for the ARM ONLY ----
    //
    // No barrier and no copy here, and that is the difference from depth. By
    // the time this event fires the velocity target has been bound as a render
    // target again and holds whatever the engine last drew into it - the frame
    // it described is gone. Its per-frame copy is issued mid-frame from
    // mgpu_mvec_transport_hook above; all this handle does is let the arm size
    // the slot's MVec region from the real resource. Zero until the probe has
    // published one, which holds the arm - see stream_on_finish_effects.
    // R300c (SLTagsMvec=1 only): size the slot's MVec region from the Streamline-declared resource once
    // SLT1 has seen it. Key absent: the probe / calibrator source exactly as live.
    const unsigned long long tagged_mvec_h =
        (rt_is_game && mgpu::t119::sltags_mvec()) ? mgpu::sltags::mvec_handle() : 0ull;
    const unsigned long long mvec_h = rt_is_game
        ? (tagged_mvec_h != 0ull ? tagged_mvec_h : mgpu::probe::mvec_source())
        : 0ull;

    // R277: the D3D12 tap, off unless MVecTap=1/2 (read once at the game chain's
    // init). Copies the census candidate here when no barrier delivered it this
    // frame. See probe.cpp tap_finish_effects for the state assumption.
    // R278b: the key, or the mode the first-launch learning turned on at arm.
    // R280: the virtual velocity target's extraction for this frame (D3D12, game
    // runtime only; a no-op unless the module armed at the chain's init). BEFORE
    // the tap: the target must hold this frame's x,y, in shader_resource, when
    // the tap copies it.
    if (rt_is_game && dev->get_api() == reshade::api::device_api::d3d12)
        mgpu::mvec_extract::on_finish_effects(cmd_list, q);
    int tap_mode = (g_mvec_tap12 != 0) ? g_mvec_tap12 : mgpu::gpu1::mvec_tap_live();
    // R280o (Fable's ladder; SF-R1 vs SF-R2): the tap is the last rung. Once the evaluate
    // route has delivered (R118: the calibrator copies the vectors the game hands DLSS, at
    // the DLSS pass), the tap yields for the rest of the session - one route at a time
    // (R106b), and no end-of-frame copy with an assumed state on top of the right one.
    // Latched rather than per frame: the evaluate route is absent in menus, and a tap that
    // came back there would copy at the wrong moment and flip the source in and out.
    // A title whose evaluate route never delivers (RE4, no table) taps exactly as before.
    // R289 (0.3.1): the same ladder with the game's own route as a rung too - on a
    // D3D12 title with an NGX contract, copies not made by the tap that landed are the
    // title's own vectors arriving. Latched like R280o. Titles without a contract
    // (no DLSS, non-NVIDIA game card) keep the tap exactly as in 0.3.0.
    const int r289_route = (rt_is_game && tap_mode != 0 && !g_r280o_eval_yield) ? mgpu::gpu1::own_route_delivered() : 0;
    if (rt_is_game && tap_mode != 0 && (g_r280o_eval_yield || r289_route != 0))
    {
        if (!g_r280o_eval_yield)
        {
            g_r280o_eval_yield = true;
            if (r289_route == 1)
                mgpu::diag::info("[MGPU][R280o] the evaluate route has delivered this title's own vectors: the R277 tap "
                                 "yields to it for the rest of this session (one route at a time, R106b).");
            else
                mgpu::diag::info("[MGPU][R289] the game's NGX contract is seen and its own route (not the tap) has delivered "
                                 "this title's vectors: the R277 tap yields to it for the rest of this session (one route "
                                 "at a time, R106b).");
        }
        tap_mode = 0;
    }
    if (rt_is_game && tap_mode != 0)
    {
        mgpu::gpu1::tap_copy_scope(true);    // R280o: copies made inside this call are the tap's, counted apart
        mgpu::probe::tap_finish_effects(cmd_list, tap_mode);
        mgpu::gpu1::tap_copy_scope(false);   // R280o
        mgpu::gpu1::set_mvec_eligible_count(mgpu::probe::mvec_eligible_count());   // R278
        // R278f: the probe's neighbours to gpu1, and gpu1's live switch to the probe.
        mgpu::gpu1::set_mvec_neighbours(mgpu::probe::mvec_pick_index(), mgpu::probe::mvec_next_same(), mgpu::probe::mvec_next_class());
        mgpu::probe::mvec_pick_lock(mgpu::gpu1::stream_producing());   // R278f-r
        const int req = mgpu::gpu1::mvec_candidate_request();
        if (req >= 0 && req != mgpu::probe::mvec_pick_index()) mgpu::probe::mvec_pick_live(req);
    }

    // R315b (MVecBarrierSource=2 only): the tail copy of the published vector buffer, before the
    // seal. WINDOW: beside the transition copy, for the judge. TAIL: the delivery; the probe's
    // transition match is told to stop. TRANSITION: nothing. Key absent / 1: two loads.
    // R315b fix 2 / R323: did the game's own DLSS evaluate for this frame? The calibrator's evaluate
    // count moved since the last game frame. Read once here, for the tail copy (MVecBarrierSource=2)
    // and for the history gate (HistoryGate=1); -1 while the title has no table. Neither key: no read.
    const bool r315_two = rt_is_game && mgpu::probe::mvec_barrier_source() == 2 && mgpu::gpu1::stream_producing();
    const bool gate_on  = rt_is_game && mgpu::gpu1::history_gate() != 0;
    bool r315_evaluated = false;
    if (r315_two || gate_on)
    {
        static unsigned long long r315_evals_seen = 0ull;
        mgpu::calibrator::table r315_t;   // the tracked SCENE feature's count (feature_evaluates() counts every handle, FG included)
        const bool have_t = mgpu::calibrator::read(r315_t);
        const unsigned long long r315_evals_now = have_t ? r315_t.evals : r315_evals_seen;
        r315_evaluated = (r315_evals_now != r315_evals_seen);
        r315_evals_seen = r315_evals_now;
        if (gate_on)
        {   // R382a (N01950's design): an FSR contract publish is this frame's hand-off to the gate as a DLSS
            // evaluate is. Counted apart, so it never starts the tail copy below. Without FfxHook the count stays 0.
            static unsigned long long r382_cf_seen = 0ull;
            const unsigned long long r382_cf_now = mgpu::calibrator::contract_frame_counter();
            const bool r382_contract_frame = (r382_cf_now != r382_cf_seen);
            r382_cf_seen = r382_cf_now;
            mgpu::gpu1::note_game_dlss(!have_t ? -1 : ((r315_evaluated || r382_contract_frame) ? 1 : 0));   // R323
        }
    }
    if (r315_two)
    {
        const int ph = mgpu::gpu1::r315_phase();
        mgpu::probe::r315_set_transition(false);   // R315b fix 3: value 2 never uses the transition route (value 1 does)
        // R315b fix 2: the tail copy only on a frame where the game evaluated DLSS. A menu, a loading
        // screen or a cutscene without DLSS records no barriers and delivers nothing - the seal goes
        // out without vectors, exactly as the transition route behaves there.
        if (ph != 2 && r315_evaluated)
        {
            mgpu::gpu1::r315_tail_scope(true);
            mgpu::probe::r315_tail_copy(cmd_list);
            mgpu::gpu1::r315_tail_scope(false);
        }
    }

    mgpu::gpu1::stream_on_finish_effects(
        reinterpret_cast<void *>(static_cast<uintptr_t>(cmd_list->get_native())),
        q_native,
        static_cast<unsigned long long>(res.handle),
        depth_h,
        mvec_h);

    if (depth_h != 0)
        cmd_list->barrier(depth_res, reshade::api::resource_usage::copy_source,
                                     reshade::api::resource_usage::shader_resource);
}

// D1: the discovery map sees a chain go away (resize, or the game recreating
// it when frame generation is switched). Off (one load) unless Discovery=1.
static void on_destroy_swapchain(reshade::api::swapchain *swapchain, bool resize)
{
    // DX11 probe: everything it made lives on this chain's device. One load when off.
    // R228: only when THIS chain is the one it was built on - the bridge's own
    // present chain is resized at arm, and that resize destroyed the probe from the
    // bridge thread while the game thread was in the same resize path (TR-6 freeze).
    if (mgpu::dx11probe::on() && swapchain != nullptr &&
        mgpu::dx11probe::is_chain(reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native()))))
        mgpu::dx11probe::shutdown();
    if (swapchain != nullptr)
        mgpu::discovery::on_swapchain(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())), false, resize);
    // D1.5a: the latency probe stops using the device when the game chain goes. Off (one load)
    // unless LatencyProbe=1.
    if (swapchain != nullptr)
        mgpu::latprobe::on_chain_destroyed(
            reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
    if (swapchain != nullptr)   // U26
        u26_chain_destroyed(reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native())));
    // D2.0: the game chain gone for good (resize=0) is our Reflex's teardown restore point -
    // a vendor call, so here and never in DllMain. Off (one load) unless OwnReflex=1.
    if (swapchain != nullptr)
    {
        mgpu::stallwatch::scope sw(mgpu::stallwatch::S_SWAPCHAIN);
        void *dch = reinterpret_cast<void *>(static_cast<uintptr_t>(swapchain->get_native()));
        mgpu::journal::on_chain_destroyed(dch, resize);
        mgpu::own_reflex::on_chain_destroyed(dch, resize);
    }
}

// T3 instrumentation: in a clean run, no destroy_device with the game's
// LUID appears while the game is running (acceptance). Every line carries
// the device's LUID, so a removal names whose device it was. When the
// destroyed device is the game's, ReShade uninit is imminent: signal the
// bridge thread to begin its orderly teardown (signal only - see
// worker::stop for why nothing here waits).
static void on_destroy_device(reshade::api::device *device)
{
    mgpu::adapter::log_device_luid("destroy_device", device);
    // R227: the D3D11 game device going away is the DX11 producer's teardown
    // point, mirroring the D3D12 game-device teardown below: the stream
    // first (its drain uses our queue and fences), then the producer.
    if (device != nullptr && device->get_api() == reshade::api::device_api::d3d11 &&
        mgpu::dx11producer::on() &&
        mgpu::dx11producer::is_game_device(
            reinterpret_cast<void *>(static_cast<uintptr_t>(device->get_native()))))
    {
        mgpu::diag::info("[MGPU][T3] D3D11 game device released - signaling bridge thread "
                         "teardown (final log lines are best effort)");
        mgpu::gpu1::stream_shutdown();
        mgpu::worker::stop();
        mgpu::journal::on_game_device_destroyed();
        mgpu::strace::mark_clean_exit();   // R313
        mgpu::stallwatch::signal_stop();
        mgpu::dx11producer::shutdown();
        mgpu::mvec_census::shutdown();   // R253: unregisters its events; nothing of its own on the device
        mgpu::tex_census::shutdown();    // R279: the instrument's events, if on
        mgpu::mvec_extract::shutdown();  // R280: releases its objects, writes MVecExtract if decided
        mgpu::lq::signal_stop();
        return;
    }

    mgpu::adapter::selection_result sel;
    mgpu::adapter::get_selection(sel);
    if (sel.game_luid_known && device != nullptr &&
        device->get_api() == reshade::api::device_api::d3d12)
    {
        if (auto *dev12 = reinterpret_cast<ID3D12Device *>(device->get_native()))
        {
            const LUID luid = dev12->GetAdapterLuid();
            if (luid.LowPart == sel.game_luid.LowPart &&
                luid.HighPart == sel.game_luid.HighPart)
            {
                mgpu::diag::info("[MGPU][T3] game device released - signaling bridge thread "
                                 "teardown (final log lines are best effort)");

                // ---- V17: CLOSE THE NGX SESSION HERE TOO ----
                //
                // stream_shutdown() already runs in the bridge thread's
                // ordered teardown. That teardown only happens if the bridge
                // loop unwinds cleanly, and NOT closing the NGX session is the
                // fault that poisons the NEXT LAUNCH of the game - five clean
                // launches followed by one crash is what a cleanup that
                // usually runs looks like.
                //
                // This event is the earliest and most reliable notice we get
                // that the game's device is going. Calling here means the
                // session is closed on paths where the bridge thread never
                // gets to its teardown at all.
                //
                // SAFE TO CALL TWICE: stream_shutdown clears the pointers it
                // uses and returns early when there is nothing left, so the
                // ordered teardown finding it already done is the normal case
                // rather than an error.
                mgpu::gpu1::stream_shutdown();

                mgpu::worker::stop();

                // D2.0: our two threads leave their loops now (the queue drains
                // first), so none of them is inside this image if ReShade
                // unloads the add-on next. A new game device re-arms them.
                mgpu::journal::on_game_device_destroyed();
                mgpu::strace::mark_clean_exit();   // R313
                mgpu::stallwatch::signal_stop();
                mgpu::tex_census::shutdown();    // R279: the instrument's events, if on (D3D12 game device)
                mgpu::mvec_extract::shutdown();  // R280 (D3D12 game device)
                mgpu::lq::signal_stop();
            }
        }
    }
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID lpReserved)
{
    switch (fdwReason)
    {
    case DLL_PROCESS_ATTACH:
        // T4 (exception 1): capture our own HMODULE before anything else.
        // Set unconditionally (even if registration is refused below) so
        // the accessor is never null in a loaded module.
        g_module = hModule;
        if (!reshade::register_addon(hModule))
        {
            // ReShade absent (e.g. an add-on-disabled build) or add-on
            // API version mismatch. No log path is guaranteed here - we
            // were refused - and returning FALSE from DllMain would
            // terminate the game process. One DebugView line, then load:
            //   [MGPU][T1] missing + this line present -> registration refused
            //   [MGPU][T1] missing + this line absent  -> add-on file not found
            // (see README, "Reading the log")
            OutputDebugStringA("[MGPU][T1] register_addon failed");
            break;
        }
        reshade::log::message(reshade::log::level::info,
            "[MGPU][T1] MGPU Link add-on registered - stock ReShade, add-on API version "
            MGPU_STR(RESHADE_API_VERSION));
        // T2: per-event logging, provisional LUID capture, one-time table
        // enumeration; the selection itself is deferred to the
        // swapchain-derived game LUID.
        {
            // R141. Before anything else this add-on says, say what it is.
            char v[420];
            snprintf(v, sizeof v,
                     "[MGPU][R141] MGPU Link (from MGPU Bridge %s) | built %s %s | add-on API 20. IDENTIFY EVERY "
                     "LOG BY THIS LINE. ReShade's own 'Registered add-on' line carries "
                     "v0.0.0.0 because that field has never been filled in, which is why "
                     "reports have had to quote the file size in bytes instead. If this line "
                     "is absent the build predates 0.2.3.",
                     MGPU_VERSION_STR, __DATE__, __TIME__);
            mgpu::diag::info(v);
        }
        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
        // PanelOverPicture (N01950): reads its key once and registers its
        // reshade_overlay event only when PanelOverPicture=1 (live_panel.cpp).
        mgpu::live_panel::attach(hModule);
        // The simple panel's layout file lives beside the add-on. init() only remembers the
        // directory (R330, F2: no file read here); panel_simple.txt is read on the first panel draw.
        mgpu::psimple::init(hModule);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);   // D1
        reshade::register_event<reshade::addon_event::set_fullscreen_state>(on_set_fullscreen_state);   // R241d observe / R242 refuse
        reshade::register_event<reshade::addon_event::create_swapchain>(on_create_swapchain);           // R242
        // T3: device lifecycle instrumentation + teardown trigger.
        reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
        // P1.5: capture one real frame. Registered last because it is the only
        // subscription that acts on the game's own command list.
        reshade::register_event<reshade::addon_event::reshade_finish_effects>(
            on_reshade_finish_effects);
        // L3: see stream_on_present. Registered unconditionally; the add-on
        // side decides whether to act on it, so the ini can turn the behaviour
        // on and off without a rebuild.
        reshade::register_event<reshade::addon_event::present>(on_present);
        // D2.0: after the game's Present. Registered here with every other
        // event (registering later, from a render thread, races ReShade's
        // unsynchronised event list). Off: the handler returns after a load.
        reshade::register_event<reshade::addon_event::finish_present>(on_finish_present);
        // MGPU Link (2026-12-05): the HUD-less frame (see hlfind). Registered here with the rest; each returns after
        // one load while there is nothing to do (LinkHudLess=0, no link, or no tone mapping shader of the game's).
        reshade::register_event<reshade::addon_event::init_pipeline>(hlfind::on_init_pipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(hlfind::on_destroy_pipeline);
        reshade::register_event<reshade::addon_event::bind_pipeline>(hlfind::on_bind_pipeline);
        reshade::register_event<reshade::addon_event::barrier>(hlfind::on_barrier);
        // and the record of one frame after it (PrintScreen; see THE FRAME AFTER TONE MAPPING, RECORDED). One load each otherwise.
        reshade::register_event<reshade::addon_event::draw>(hlfind::on_draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(hlfind::on_draw_indexed);
        reshade::register_event<reshade::addon_event::dispatch>(hlfind::on_dispatch);
        reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(hlfind::on_indirect);
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(hlfind::on_bind_rts);
        reshade::register_event<reshade::addon_event::begin_render_pass>(hlfind::on_begin_pass);
        reshade::register_event<reshade::addon_event::end_render_pass>(hlfind::on_end_pass);
        reshade::register_event<reshade::addon_event::copy_resource>(hlfind::on_copy_res);
        reshade::register_event<reshade::addon_event::copy_texture_region>(hlfind::on_copy_tex);
        reshade::register_event<reshade::addon_event::reset_command_list>(hlfind::on_reset_list);
        // V65: the bridge steps aside while the game's overlay is open.
        reshade::register_event<reshade::addon_event::reshade_open_overlay>(
            on_reshade_open_overlay);
        // R158: which runtime is which, for the global overlay key. Registered
        // unconditionally and inert unless dcomp_explicit_off_single_display()
        // - these two only ever store and clear a pointer.
        reshade::register_event<reshade::addon_event::init_effect_runtime>(
            on_init_effect_runtime);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(
            on_destroy_effect_runtime);
        // P9.1. NOT initialised here. The probe reads mgpu.ini, and file I/O
        // inside DllMain runs under the loader lock, where the CRT is entitled
        // to load a locale DLL and deadlock against the lock we are already
        // holding. It is initialised from on_init_swapchain instead, which is
        // on the game's render thread with the loader lock long released - the
        // same thread the probe's own register_event calls belong on anyway.
#if defined(MGPU_HAVE_IMGUI)
        reshade::register_overlay("MGPU Link", draw_link_note);   // the bridge's long panel (draw_mgpu_overlay) is no longer shown
        reshade::register_event<reshade::addon_event::reshade_overlay>(u26_on_overlay);   // U26: the bridge's own on-screen display
        reshade::log::message(reshade::log::level::info,
            "[MGPU][P6.4] overlay panel registered - open the ReShade overlay (Home) over the "
            "BRIDGE window to get passes, the neural on/off and the intensity sliders. The "
            "CTRL+ALT+F8/F9/F11 hotkeys still work and drive the same values.");
#else
        reshade::log::message(reshade::log::level::warning,
            "[MGPU][P7.1] NO OVERLAY PANEL IN THIS BUILD - imgui.h was not on the include path "
            "when this compiled, and reshade.hpp only wires up the ImGui function table when "
            "IMGUI_VERSION_NUM is defined ahead of it. Nothing else is affected: use the "
            "CTRL+ALT+F8 / F9 / F11 hotkeys, which drive exactly the same values. To get the "
            "panel, put ImGui 1.92.5's imgui.h and imconfig.h (tag 3912b3d, the commit ReShade "
            "18deaa52 pins at deps/imgui) somewhere on the include path. A target_include_"
            "directories line pointing at a directory that does not exist is silently ignored "
            "by CMake and __has_include then just says no, which is how this warning survives "
            "an edit to CMakeLists that looked correct.");
#endif
        break;

    case DLL_PROCESS_DETACH:
        // Both unload paths only signal the stop event and return.
        // DllMain runs under the loader lock, and a thread cannot finish
        // exiting without that lock (its exit dispatches
        // DLL_THREAD_DETACH to every loaded module): a join here would
        // deadlock, and a timed-out join would leave a live thread
        // pointing into a DLL that is about to unmap. The mutex is never
        // held across a wait (see worker::stop).
        //
        //   lpReserved != NULL: process exit. Windows terminated every
        //   other thread before this call; the bridge thread is dead and
        //   the OS reclaims its GPU objects. The signal is ceremonial.
        //   lpReserved == NULL: dynamic FreeLibrary (ReShade unloading
        //   us). The bridge thread is live; it tears down the GPU 1
        //   objects itself once it wakes (T4: window, class, device,
        //   adapter - in that order, on its own thread). API 20 has no
        //   reshade_unload event to drive the teardown from earlier, so if
        //   the FreeLibrary happens first the GPU 1 device is simply leaked
        //   - explicitly in scope at P0. A hang is not.
        // ---- V21: CLOSE THE NGX SESSION HERE TOO. LAST RESORT AND IT IS NEEDED. ----
        //
        // Measured 2026-09-13 on a CLEAN exit: ReShade goes
        //     Destroyed runtime environment -> Unregistered add-on -> Exiting
        // and NEVER RAISES destroy_device. So both of the other call sites -
        // on_destroy_device and the bridge thread's ordered teardown - are
        // hooked to events that did not happen, the NGX session stayed open,
        // and the NEXT launch of the game paid for it. That is the "open it
        // twice and it fixes itself" symptom.
        //
        // ONLY ON THE FreeLibrary PATH. lpReserved == NULL means ReShade is
        // unloading us while the process lives, which is when the device is
        // still valid and there is something to close. lpReserved != NULL is
        // process termination: every other thread is already dead, and calling
        // into a vendor DLL there is how DllMain rules get broken.
        //
        // Still under the loader lock, which is why this is the LAST of three
        // call sites rather than the first, and why stream_shutdown announces
        // every vendor call before making it. If the process dies here, the
        // log names which one.
        if (lpReserved == nullptr)
        {
            mgpu::mvec_extract::shutdown();   // R280c: the only teardown a clean exit reaches (V21); releases the module's objects
            mgpu::diag::info("[MGPU][T3] FreeLibrary unload - closing the NGX session from "
                             "DllMain, because ReShade does not always raise destroy_device "
                             "and an unclosed session poisons the next launch.");
            mgpu::gpu1::stream_shutdown();
        }
#if defined(MGPU_HAVE_IMGUI)
        reshade::unregister_overlay("MGPU Link", draw_link_note);
#endif
        // P9.1 before worker::stop: unregistering our events while the game
        // thread may still raise them is the one ordering that matters here,
        // and DllMain is single-threaded with respect to ReShade's dispatch.
        mgpu::probe::shutdown();
        mgpu::worker::stop();
        // R101c: PUT THE IMPORT SLOTS BACK BEFORE THIS DLL GOES AWAY.
        // ~150 modules hold pointers into this image. Unloading without
        // restoring them leaves every one of those slots aimed at unmapped
        // memory, and the next GetProcAddress anywhere in the process walks
        // into it. This is what stopped Dragon Sword launching.
        // D1: the same for the discovery map's NvAPI thunks. A no-op unless
        // Discovery=1 installed them.
        mgpu::discovery::uninstall();
        mgpu::altffx::uninstall();   // R381: the FSR DLL's two entries get their bytes back (nothing unless the hook is live)
        mgpu::slcam::uninstall();    // R379: the slSetConstants slots go back (nothing unless the tap is installed)
        mgpu::altngx::uninstall();   // R377: the three entries of _nvngx.dll get their bytes back (nothing unless the hook is live)
        inwatch::remove();           // the game window thread's message hook (its procedure is in this file)
        mgpu::simwait::uninstall();  // U40: NvAPI_D3D_SetLatencyMarker's entry gets its bytes back (nothing unless the hook is live)
        mgpu::calibrator::uninstall();
        // D2.0: our two threads leave their loops (waited for only on the
        // FreeLibrary path, max 300 ms each), then the journal's close line,
        // written directly. All three are no-ops when their key was off.
        mgpu::stallwatch::stop(lpReserved != nullptr);
        mgpu::lq::stop(lpReserved != nullptr);
        mgpu::journal::session_close_direct(lpReserved != nullptr ? "DLL_PROCESS_DETACH, process exit"
                                                                  : "DLL_PROCESS_DETACH, FreeLibrary unload");
        mgpu::strace::mark_clean_detach(lpReserved != nullptr);   // R313a: file only; one relaxed load when the trace is off
        reshade::unregister_addon(hModule);
        break;
    }
    return TRUE;
}
