// SPDX-License-Identifier: MIT
// MGPU Link - what the add-on (in the game, on the render card) and the output program (its own process, on the
// neural card) share. One file mapping with this header, RING sets of shared textures, one shared fence, one event.
//
// Names, all in the session's namespace:  Local\MgpuLink_<game pid>_<gen>_<what>
//   hdr    the file mapping holding mgpu_link_header
//   ev     auto-reset event, set once per published frame (and when quit is raised)
//   fence  ID3D12Fence, shared: its value is the number of frames whose copies the neural queue has finished
//   c<k> d<k> m<k>   colour, depth and motion vectors of ring slot k (ID3D12Resource, shared, same adapter)
#pragma once
#include <stdint.h>

#define MGPU_LINK_MAGIC   0x4B4C474Du   // 'MGLK'
#define MGPU_LINK_VERSION 11u   // 10 (2026-12-05): the HUD-less frame (h<k>, MGPU_LINK_HAS_HUDLESS, hl_*)
                                // 11 (2026-12-07): the HUD region in tiles (hl_tile_*)
// THE HUD REGION IN TILES (2026-12-07): the frame cut into squares of this many pixels, counted row by row from the
// top left; tile i has bit (i & 31) of word (i >> 5). A frame with more tiles than the words hold crosses whole.
#define MGPU_LINK_TILE_PX    128u
#define MGPU_LINK_TILE_WORDS 64u
#define MGPU_LINK_RING    3u

#define MGPU_LINK_HAS_DEPTH 1u
#define MGPU_LINK_HAS_MVEC  2u
#define MGPU_LINK_MV_FITTED 4u   // the game's vectors had another size than the shared textures: resampled on the game's card
#define MGPU_LINK_HAS_SPAN  8u   // span_total16 and cut_total16 of the slot are told
#define MGPU_LINK_HAS_HUDLESS 16u   // h<k> of the slot holds this frame's picture before the HUD (see hl_fmt)
#define MGPU_LINK_HAS_UI      32u   // h<k> of the slot holds the game's R8G8B8A8 HUD layer instead, byte for byte (Cyberpunk 2077)

// osd_flags: what the on-screen display shows (the add-on's own switches: OsdFps, OsdFrameTime, OsdGameFps, OsdLatency)
#define MGPU_LINK_OSD_FPS       1u
#define MGPU_LINK_OSD_FRAMETIME 2u
#define MGPU_LINK_OSD_GAMEFPS   4u
#define MGPU_LINK_OSD_LATENCY   8u

// The output side's panel changes a setting: one of these keys and its new value travel to the add-on, which applies
// it and writes it to mgpu.ini (the add-on owns the settings; the output program only shows and asks).
#define MGPU_LINK_SET_OSD_FPS       1u   // 0 / 1
#define MGPU_LINK_SET_OSD_FRAMETIME 2u   // 0 / 1
#define MGPU_LINK_SET_OSD_GAMEFPS   3u   // 0 / 1
#define MGPU_LINK_SET_OSD_LATENCY   4u   // 0 / 1
#define MGPU_LINK_SET_OSD_CORNER    5u   // 0..3
#define MGPU_LINK_SET_OSD_SCALE     6u   // text size x10, 3..60
#define MGPU_LINK_SET_OWN_DLSS5     7u   // 0 / 1
// The game's frame rate while frames go to the output program (the add-on holds the game; mgpu.ini LinkFpsMode, LinkFps).
#define MGPU_LINK_SET_LOCK_MODE     8u   // 0 not held, 1 held at the fixed rate, 2 automatic: the display's rate / frames shown per game frame
#define MGPU_LINK_SET_LOCK_FPS      9u   // the fixed rate x100 (1000..48000); written to mgpu.ini
#define MGPU_LINK_SET_LOCK_AUTO    10u   // the automatic rate x100 as the output program works it out now; not written
#define MGPU_LINK_SET_HUDLESS      11u   // 0 / 1: the HUD-less frame is sent (mgpu.ini LinkHudLess; from the next start)
#define MGPU_LINK_SET_MENU_FPS     13u   // x100: the rate frames go across in a menu (the display's rate / 1.04); not written
#define MGPU_LINK_SET_UI_AUTO      15u   // 0 / 1: the HUD layer looked for in any game (experimental; mgpu.ini LinkUiAuto, from the next start)
#define MGPU_LINK_SET_MENU_HOLD    14u   // x100: the rate the game is held at in a menu; 0 = not held (the panel, HostMenuFps)
#define MGPU_LINK_SET_LOCK_AT      12u   // 0 / 1: where the game is held - 1 at its simulation start (FGLockAt=1), 0 after its present
#define MGPU_LINK_SET_PTR_RESTORE 16u   // 0 / 1: a pointer that jumps to the top left corner is put back (mgpu.ini PtrRestore; at once)
#define MGPU_LINK_SET_KEYS 17u           // keys are below this
#define MGPU_LINK_PANEL_STALE_MS 400u    // see host_panel_ms
#define MGPU_LINK_PANEL_WAIT_MS 3000u    // see hold_state: the longest wait for keys to be released
#define MGPU_LINK_SETS 8u                // places in the ring below

#pragma pack(push, 8)
struct mgpu_link_set { uint32_t key; int32_t value; };
struct mgpu_link_slot
{
    uint64_t frame;        // the stream's frame number
    int64_t  qpc_submit;   // when the game handed this frame over (QueryPerformanceCounter, the game's process); 0 = not known
    int64_t  qpc_record;   // when the add-on recorded the copies into the shared set
    int64_t  qpc_publish;  // when the add-on published it
    float    mv_scale_x;   // vectors x this = pixels at the GAME's vector extent (mvec_w x mvec_h), elapsed frames included
    float    mv_scale_y;
    uint32_t reset;        // 1 = no usable history across this frame (first frame, a cut, a stall)
    uint32_t flags;        // MGPU_LINK_HAS_*
    float    elapsed;      // game frames this frame spans
    // Running totals over every frame RECORDED, shown or not (16 bits, they wrap; only differences count; told when
    // flags has MGPU_LINK_HAS_SPAN). The vectors of a frame lead back `elapsed` game frames, to the frame recorded before
    // it. The output program may not have shown that one: it was behind and left it out, or the add-on never published
    // it. The difference of span_total16 between two frames it does show is the number of game frames between THEM,
    // and a change of cut_total16 says a cut lay in between.
    uint16_t span_total16; // game frames, summed over the recorded frames
    uint16_t cut_total16;  // recorded frames that were a cut (reset)
    // The size of the game's own vector texture when this frame was recorded. The shared vector textures keep the
    // size of the first one (mvec_w x mvec_h in the header); when the game changes its DLSS option its vectors get
    // another size and are resampled to that first size on the game's card, at the game's DLSS call. Their VALUES
    // are untouched, so mv_scale_* still means "pixels at THIS extent". 0 = not told: the header's size.
    uint32_t mv_ext_w, mv_ext_h;
    // The game's own camera for this frame, as the game states it to Streamline (sl::Constants at its slSetConstants
    // call; the add-on reads it there): what a game's own frame generation is given. The output program puts it in
    // place of the assumed camera (60 degrees, never moving) that an add-on on that side has to make up, because
    // nothing of it travels with a DLSS call. cam_ok 0 = not known for this frame: the assumed one stays.
    // Matrices row-major as Streamline has them; clip_to_prev / prev_to_clip lead across the whole step from frame
    // cam_prev (the frame recorded before this one) to this frame, more than one game frame when one was left out.
    uint32_t cam_ok;        // 1 = the fields below are the game's
    uint32_t cam_frames;    // game frames the step spans
    uint64_t cam_prev;      // the stream frame the step starts from
    float    cam_c2p[16], cam_p2c[16], cam_v2c[16], cam_c2v[16];
    float    cam_pos[3], cam_up[3], cam_right[3], cam_fwd[3];
    float    cam_near, cam_far, cam_fov, cam_aspect;   // as stated (Streamline's "invalid" float where the game states none)
    float    cam_jit_x, cam_jit_y;                       // jitterOffset, in pixels of the game's render size
    uint8_t  cam_tail[16];  // sl::Constants bytes 440..455 as the game stated them: motionVectorsInvalidValue (float),
                            // depthInverted, cameraMotionIncluded, motionVectors3D, reset, orthographicProjection,
                            // motionVectorsDilated, motionVectorsJittered (one byte each: 0 no, 1 yes, 2 not stated),
                            // a pad byte, minRelativeLinearDepthObjectSeparation (float)
    uint32_t cam_ver;       // the structVersion the game's struct carried (1: the last float is not part of it)
    uint32_t cam_pad;
    float    cam_mvs_x, cam_mvs_y;   // mvecScale as the game states it to Streamline (for the output program's log only:
                                     // the vectors this link carries are the ones of the game's DLSS call, with that call's scale)
};

struct mgpu_link_header
{
    uint32_t magic, version, bytes;
    uint32_t game_pid, gen;
    uint32_t adapter_luid_low;
    int32_t  adapter_luid_high;
    uint32_t width, height, color_fmt;
    uint32_t color_space;      // what the game's chain stated: 1 sRGB, 2 scRGB (linear), 3 HDR10 ST.2084, 4 HLG, 0 other; 0xFFFFFFFF = never stated
    uint32_t depth_w, depth_h, depth_fmt, depth_inverted;
    uint32_t mvec_w, mvec_h, mvec_fmt;
    uint32_t ring;
    uint32_t shared_flags;     // D3D12_RESOURCE_FLAGS the shared textures were made with (the host only reports it)
    volatile uint32_t quit;    // add-on -> host: stop
    uint32_t pad0;
    volatile uint64_t produced;   // frames published; the newest is in slot (produced - 1) % ring
    volatile uint64_t bridge_shows;   // frames the add-on's own thread presented instead (no neural result: a menu, a loading screen)
    volatile uint32_t overlay_open;   // the game's ReShade overlay is open: the host's window is out of the way while it is
    volatile uint32_t osd_flags;      // MGPU_LINK_OSD_* (live: the add-on's panel changes them while playing)
    volatile uint32_t osd_corner;     // 0 top left, 1 top right, 2 bottom left, 3 bottom right
    volatile uint32_t osd_scale10;    // text size x10 (the add-on's OsdScale)
    volatile int32_t render_lat_us;   // the driver's render latency for the game's card, microseconds; -1 = none
    volatile int32_t pre_lat_us;      // simulation start -> the game's present call, microseconds; -1 = none
    uint32_t pad1;
    int64_t  qpc_freq;
    mgpu_link_slot slot[4];
    // host -> add-on, for the add-on's log only
    volatile uint32_t host_state;      // 0 starting, 1 running, 2 running without frame generation inputs, 9 failed
    volatile uint32_t host_pid;
    volatile uint64_t host_presented;  // frames the host has presented
    volatile uint64_t host_skipped;    // published frames the host never showed (it was behind)
    volatile uint64_t host_heartbeat;  // counts up while the host's loop runs
    volatile int64_t  host_lat_us;     // mean submit -> the host's Present call over its last report, microseconds
    // add-on -> host: for the output side's panel
    volatile uint32_t own_dlss5;       // 1 = the add-on runs DLSS 5 itself, 0 = it leaves it to the output side
    // host -> add-on: the output side's panel and keys
    volatile uint32_t game_panel_req;  // counts up; each step asks the add-on to open / close the game side's ReShade panel
    volatile uint32_t set_put;         // settings written so far; number i is in set[i % MGPU_LINK_SETS]
    uint32_t pad2;
    mgpu_link_set set[MGPU_LINK_SETS];
    // add-on -> host: the game's frame rate lock as the add-on has it
    volatile uint32_t lock_mode;       // 0 not held, 1 fixed, 2 automatic
    volatile uint32_t lock_fps100;     // the fixed rate x100 (LinkFps)
    volatile uint32_t lock_now_fps100; // the rate the game is held at now, x100; 0 = not held
    uint32_t pad3;
    // host -> add-on: the output side's panel is open. The game keeps the focus; the add-on has the game side's
    // ReShade keep the keyboard and the mouse from the game meanwhile. GetTickCount64() of the host's last loop with
    // the panel open, 0 = closed: a figure older than MGPU_LINK_PANEL_STALE_MS counts as closed (the host is gone).
    volatile uint64_t host_panel_ms;
    // add-on -> host, for the host's log: how the add-on stands with that. The game's input is held only once no
    // key and no mouse button is down (a key the game saw go down must be seen to go up by it: ReShade keeps
    // releases from the game once it has blocked a repeat of that key, and the game then has it down for good).
    volatile uint32_t hold_state;      // 0 not held, 1 asked but a key is still down, 2 held
    volatile uint32_t hold_wait_ms;    // state 2: how long the wait for the release was
    volatile uint32_t hold_vk;         // state 1: a key that is down; state 2: the key still down when the wait ran out, 0 = none
    uint32_t pad4;
    // add-on -> host, for the host's log: the resampling above could not be set up. 0 = fine; else the step that
    // failed (1 format, 2 compiler, 3 shader, 4 root signature, 5 pipeline, 6 views, 7 texture, 9 another device or size)
    volatile uint32_t mv_fit_fail;
    volatile int32_t  mv_fit_hr;       // its HRESULT
    // THE HUD-LESS FRAME (2026-12-05). The game's picture right after its tone mapping, before the HUD is drawn on it
    // (found by the add-on in the game's own commands; Crimson Desert's tone mapping shader). In h<k>, a texture like
    // c<k>, for the frames whose slot carries MGPU_LINK_HAS_HUDLESS. hl_fmt 0: there are no h<k> this session.
    uint32_t hl_fmt, hl_w, hl_h;
    volatile uint32_t hl_sent;         // add-on -> host, for the host's log and panel: frames that carried it so far
    // THE HUD REGION IN TILES (2026-12-07). h<k> is as large as the frame (33 MiB at 4K) and crossed between the cards
    // whole, for a HUD that covers a few percent of it. The output program measures, tile by tile, where h<k> holds
    // HUD (its HUD-less step counts the pixels anyway) and says so here; the add-on then carries those tiles alone,
    // plus a sixteenth of the others in turn (so that a HUD mark that appears elsewhere is seen within 16 frames), and
    // fills the rest of h<k> on the output card: with the frame itself (the HUD-less frame: no HUD there, so the two
    // are equal) or with nothing (the UI layer). h<k> is whole either way - the output program reads it as before.
    volatile uint32_t hl_tile_on;      // host -> add-on: 1 = hl_tile_bits is to be followed, 0 = the region crosses whole
    volatile uint32_t hl_tile_frames;  // add-on -> host, for its log and panel: frames whose region crossed in tiles so far
    volatile uint32_t hl_tile_bytes;   // add-on -> host: the bytes that crossed for the newest of them (the whole region: width x height x 4)
    volatile uint32_t hl_tile_rects;   // add-on -> host: the pieces they crossed in
    volatile uint32_t hl_tile_bits[MGPU_LINK_TILE_WORDS];   // host -> add-on: the tiles that hold HUD (word by word; a mix of two sets for a frame does no harm)
};
#pragma pack(pop)
