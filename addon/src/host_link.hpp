// SPDX-License-Identifier: MIT
// MGPU Link (stage 2): the neural card's finished frame leaves the game's process.
//
// WHAT THIS IS FOR
//
// Everything after the neural frame is final - frame generation, pacing, the present - used to happen inside the
// game's process, by this add-on's own code, and every feature there had to be written into the add-on. With the
// link the finished frame (and the vectors and the depth it belongs to) is copied into textures shared with a
// second process, the output program (mgpu_host\mgpu_host.exe), which owns a device and a swap chain on the neural
// card. To add-ons loaded there (MFG Unlock, unmodified) that program is a game on the neural card.
//
// THE CONTRACT
//   - HostLink in mgpu.ini: absent or 1 = on (this add-on exists for it), 0 = off: nothing below runs and the
//     add-on behaves as the bridge it was built from.
//   - While on, the add-on's own frame generation is not armed (the caller skips mgpu::fg::arm).
//   - NEVER FATAL. Anything that fails to come up, and a host that exits, turns the link off for the arm, loudly;
//     the bridge thread then presents the frame itself, as without the link.
//   - A frame goes to the host only when record() ran for it. Frames without (a menu, a loading screen) are
//     presented by the bridge thread as today; the host hides its window when no frame has come for a while.
//   - While frames go to the host the add-on's own picture (its window or composition visual) is hidden; it comes
//     back the moment the bridge thread shows a frame itself. While the game's ReShade overlay is open both are
//     out of the way.
//   - Three shared sets. The host copies what it needs out of the newest one right away; a set is written again
//     three frames later.
//   - Threads: arm / record / handoff / release on the bridge thread. on(), lock_step_us(), note_colour_space()
//     from any thread (atomics only).
//   - DLSS 5 IS THE OUTPUT SIDE'S (2026-12-01). The frame goes to the output program as the game made it, with its
//     vectors and depth, and an add-on loaded there (RenoDX DLSS) does DLSS 5. This add-on creates no DLSS 5 pass of
//     its own, so the model is on the neural card once, not twice. OwnDlss5=1 in mgpu.ini (absent = 0, no switch in
//     any panel) still brings the old passes back at the next start, until that code is taken out.
//   - Lines: [MGPU][LINK].
#pragma once
#include <windows.h>
#include <d3d12.h>

namespace mgpu::hostlink
{
// At arm, where frame generation is armed. Reads the keys. True = the link is on: do not arm mgpu::fg.
bool arm(ID3D12Device *ndev, unsigned w, unsigned h, unsigned mvec_w, unsigned mvec_h, bool depth_inverted);
bool on();
// The game's chain stated a colour space (any thread).
void note_colour_space(int code);
// Bridge thread, when frame f's seal is read: the time the game handed that frame over. This comes AFTER record(f)
// (the seal comes off the card with the finished pass) and before handoff(), so it is written into the set
// record() filled for f. (The bridge's own figure had this one frame out until its U38.)
void note_record_qpc(long long qpc, unsigned long long f);
// The game's thread: the on-screen display's switches as the panel has them now (MGPU_LINK_OSD_* bits, corner, size x10).
void note_osd(unsigned flags, unsigned corner, unsigned scale10);
// Bridge thread, once per evaluated frame before record(): the vector scale the stream uses now.
void scale_now(float x, float y);
// THE GAME'S VECTORS AT ANOTHER SIZE (2026-12-02). The game's thread, at each vector copy: the size of the game's own
// vector texture, and whether it was resampled to the lane's size (gpu1_context, mvfit). Travels with each frame,
// so that the output program scales the vectors by the size they were written for. note_mv_fit_failed: once.
void note_mv_source(unsigned w, unsigned h, bool fitted);
void note_mv_fit_failed(unsigned step, long hr);
// Bridge thread, in the consume list, nr_final in UNORDERED_ACCESS, mvec / depth in NON_PIXEL_SHADER_RESOURCE or null.
void record(ID3D12GraphicsCommandList *cl, ID3D12CommandQueue *nq, ID3D12Resource *nr_final,
            ID3D12Resource *mvec, ID3D12Resource *depth, float mv_el, unsigned long long f);
// Bridge thread, where present_frame would be called, after the consume list was submitted.
// True: the frame went to the host, the caller must NOT present. False: present as today.
bool handoff();
// THE HUD-LESS FRAME (2026-12-05). Frame generation on the output side smears the HUD: it is handed the finished
// frame, HUD and all. The game's picture right after its tone mapping - the scene finished, the HUD not drawn yet - is
// taken in the game's own command list (dllmain: the tone mapping shader's pipeline, then the first texture of the
// frame's size that this list turns from UNORDERED_ACCESS into a shader resource), copied into a region of the frame's
// slot (gpu1_context, hl_copy), carried over with the slot and copied into h<k> next to the frame (record_hl). The
// output program hands it to frame generation as the HUD-less colour, and to an add-on's DLSS 5 in place of the frame.
// hudless_wanted(): LinkHudLess in mgpu.ini (absent = 1), with the link; read once.
bool hudless_wanted();
// THE TONE MAPPING SHADER, LEARNED (2026-12-12): Crimson Desert's update of 2026-12-11 changed its tone mapping shader, and the
// CRC-32 the HUD-less frame was found by (dllmain, hlfind::kTonemap) was never seen again. In a game with no known way the
// add-on now looks for the step itself (dllmain, hlfind: learn) and keeps what it found in mgpu.ini (LinkTonemapCrc, as
// 0x........), read at the next start beside the known ones. LinkTonemapLearn=0 in mgpu.ini: no looking.
unsigned tonemap_crc_saved();          // 0: none kept
bool tonemap_learn_wanted();
bool tonemap_crc_save(unsigned crc);   // writes LinkTonemapCrc into mgpu.ini; false when it could not
// THE UI LAYER'S FINAL PASS, LEARNED (2026-12-13): Cyberpunk 2077's update of 2026-12-11 changed the pixel shader of its
// final pass (dllmain, hlfind::kUiComposite), the pass that lays the game's HUD layer over the scene. In a game with no
// known way, once the tone mapping was looked for in vain, the add-on looks for that pass itself (dllmain, hlfind: ul_*)
// and keeps it in mgpu.ini (LinkUiCrc). LinkTonemapLearn=0 stops this looking as well.
unsigned ui_crc_saved();          // 0: none kept
bool ui_crc_save(unsigned crc);   // writes LinkUiCrc into mgpu.ini; false when it could not
// A way to the HUD-less picture is known in this game (dllmain: the tone mapping shader of Crimson Desert was created).
// Asked at the arm: without one no region is laid out in the slot, so nothing extra crosses to the other card.
void note_hl_source();
void note_hl_ui();          // the source is the game's HUD layer (R8G8B8A8; MGPU_LINK_HAS_UI), not a picture without the HUD
bool hl_is_ui();
// ui_auto(): LinkUiAuto in mgpu.ini (absent = 0), with the HUD-less frame wanted; read once. EXPERIMENTAL: in a game with
// no way of its own (no known shader), the HUD layer is looked for (dllmain, THE UI LAYER, FOUND BY ITSELF).
bool ui_auto();
bool hl_source_known();
// Bridge thread, right after record() of the same frame, only when that frame's slot holds the HUD-less copy: `at` is
// its place in the transfer buffer, `fp` its layout.
void record_hl(ID3D12GraphicsCommandList *cl, ID3D12Resource *xfer, unsigned long long at, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &fp);
// THE HUD REGION IN TILES (2026-12-07; host_link_proto.h says what it is). The frame is cut into squares of HL_TILE_PX
// pixels; the output program says which of them hold HUD.
//   hl_tiles: the game's thread, at its copy. True = the output program's word is there and to be followed; `bits`
//     (HL_TILE_WORDS words) is then the set of tiles that hold HUD. False = the region crosses whole, as before.
//   hl_rect: one piece of the region as the game's thread packed it: the pixels x, y, w, h of the picture, at `off`
//     bytes from the region's start, its rows `pitch` bytes apart.
//   record_hl_tiles: in place of record_hl for such a frame. h<k> is first made whole on this card - the frame itself
//     (the HUD-less frame) or nothing (the UI layer) - then the pieces are laid over it.
constexpr unsigned HL_TILE_PX = 128u, HL_TILE_WORDS = 64u;
// THE OUTPUT PROGRAM, STARTED AGAIN (2026-12-08; host_link.cpp says what it is). For the game side's tab:
//   why: 0 = it never stopped by itself in this run; 1 it exited (code = its exit code), 2 it reported a failure,
//        3 it showed nothing for 30 s and was stopped, 4 the output card's device in the game is gone too (code = the
//        reason, a driver reset: nothing here can be started again), 5 the link's own objects could not be made again
//   restarts: times it was started again so far | retry_ms: until the next start, -1 = none pending
//   final: it is not started again (too often, too soon after a start, or why 4/5)
struct lost_info { int why; unsigned code; int restarts; int retry_ms; bool final; };
lost_info lost();
struct hl_rect { unsigned short x, y, w, h; unsigned off, pitch; };
bool hl_tiles(unsigned *bits);
void record_hl_tiles(ID3D12GraphicsCommandList *cl, ID3D12Resource *xfer, unsigned long long at,
                     const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &fp, const hl_rect *r, unsigned n, unsigned long long bytes);
// The game's thread (dllmain's barrier event): copy `res` (now in COPY_SOURCE; `fmt` a DXGI_FORMAT) into the slot of
// the frame being recorded. True = copied; false = not for this frame (not armed, another size or format, already done,
// the lock busy). hl_size(): the frame's size as the stream was armed with, false before the arm. (gpu1_context.cpp)
bool hl_copy(void *cmd_list, unsigned long long res, unsigned w, unsigned h, unsigned fmt);
bool hl_size(unsigned &w, unsigned &h);
// The game's thread: the rate lock's step in microseconds while frames are going to the host, else 0.
int lock_step_us();
// The game's thread, when the driver's latency report was read: render latency and simulation start -> the game's
// present call, microseconds (-1 = none). They travel to the host for its on-screen display.
void note_latency(int render_us, int pre_us);
// The game's ReShade overlay opened or closed (the thread the overlay event runs on). While it is open the host's
// window is hidden, so the overlay - drawn on the game's own picture - can be seen and used.
void overlay(bool open);
// True while frames are going to the host (any thread). The add-on's own picture must then stay hidden: nothing
// presents it, so shown it would be a still frame over the host's window.
bool owns_picture();
// The add-on's own DLSS 5 (OwnDlss5; any thread). own_dlss5() is the switch as it stands, set_own_dlss5() the
// panel's change (the caller writes the key). skip_own_dlss5() is what the consume loop asks once per frame: true =
// the link is on and the switch is off, the passes are not run for this frame.
bool own_dlss5();
// The depth of the game's own DLSS call for the link (LinkDepthDlss, absent = 1; any thread, the file is read once):
// gpu1_context stream_depth_eval. 0 = the depth tap alone, as before.
bool depth_at_dlss();
// The link is asked for (HostLink absent or 1; the file is read once, any thread) - known before the stream arms,
// which on() is not. With it the vectors travel by the copy at the game's DLSS call alone (no second region for the
// tail copy, no judge between the two: gpu1_context, the arm), because the depth is taken at that call too.
bool wanted();
// The vectors' lane is two 16-bit floats per texel instead of the game's two 32-bit ones (LinkMvHalf, absent = 1;
// only with wanted()). The output program hands them on as 16-bit floats anyway; this halves what crosses for them.
bool mv_half();
void set_own_dlss5(bool on);
bool skip_own_dlss5();
// The stream's bring-up, when it created no DLSS 5 pass because skip_own_dlss5() said so: from here on the passes
// cannot run this session whatever the switch or the link's state, and skip_own_dlss5() stays true.
void note_no_own_passes();
// Any thread, before or after the arm: true = this add-on is to touch no DLSS 5 at all this session - no NGX session
// of its own, nvngx_dlssnr.dll never opened (HostLink is not 0 and OwnDlss5 is not 1). The start-up probe and the
// stream's bring-up both ask. The file then only has to be where the output side's add-on looks for it (mgpu_host).
bool no_own_ngx();
// ONE PANEL, ONE KEY. While frames go to the output program, Home belongs to its panel (MGPU Link, MFG Unlock and
// the other add-ons there). The game side's ReShade panel - this add-on's old, long one - then opens only when the
// output program asks for it (Ctrl+Home there).
//   blocks_game_panel(): the overlay event asks before the game side's panel opens. True = do not open it.
//   panel_allow(): set around this add-on's own open_overlay call, so that the question above answers false.
//   take_game_panel_request(): the game's thread, once per present. True = the output program asked: toggle it.
//   game_panel_open(): the state overlay() was last told.
//   next_setting(): the game's thread, once per present until it returns false: a setting the output side's panel
//     changed (MGPU_LINK_SET_* and its value). The caller applies it and writes mgpu.ini.
bool blocks_game_panel();
void panel_allow(bool on);
bool take_game_panel_request();
bool game_panel_open();
bool next_setting(unsigned &key, int &value);
// THE OUTPUT SIDE'S PANEL IS OPEN (2026-12-02). The game keeps the focus all the while - a game that loses it comes
// back in its pointer mode, as after Alt+Tab - so the game side's ReShade is what keeps keys and mouse from the game:
// the game's thread asks this once per present and calls block_input_next_frame() on the game's runtime while true.
// It turns true only once no key and no mouse button is down (at most MGPU_LINK_PANEL_WAIT_MS later): every key the
// game saw go down, it has then seen go up. ReShade lets a release through only if it blocked no press of that key,
// and a held key repeats - so a key held while the hold began stayed down for the game (the character kept walking).
// The game's thread only.
bool host_panel_holds_input();
// THE GAME'S FRAME RATE while frames go to the output program. LinkFpsMode in mgpu.ini: 0 = not held, 1 = held at
// LinkFps, 2 (absent) = automatic - the rate the output program works out from its display and from how many frames
// reach the display per game frame (display rate / 1.04 / that count: 38.46 at 3 on 120 Hz, 57.69 at 2). Until the
// output program has said its figure, automatic uses LinkFps. Any thread; the caller writes the keys.
//   set_lock(mode, fps100): the panel's change; -1 leaves that one as it is.
//   set_lock_auto(fps100): the output program's figure for the automatic mode.
void set_lock(int mode, int fps100);
void set_lock_auto(int fps100);
void set_menu_fps(int fps100);
void set_menu_hold(int fps100);  // the rate the game is held at in a menu (0 = not held)
bool menu_skip_frame();          // a menu (no vectors): this game frame does not go across (only frames a display's interval apart do)   // the rate a menu is held at (the output program: the display's rate / 1.04)
// Stream release, before the neural device goes.
void release();
}
