// MGPU Bridge - structured diagnostic logging (brief, section 08)
//
// D2.0-5 (0.3.0 R&D): NO LOG WRITE ON A HOT THREAD.
//
// Requiem, 2026-10-05: at one spot of the game (loading into gameplay) a
// ReShade log line took ~1 s to write instead of ~1 ms (C6: 14:42:21-25). Our
// code wrote log lines from the game's render thread and, on the bridge
// thread, while holding s.cs - the mutex the game's render thread takes every
// frame. A slow line therefore held the GAME: 49 s freezes (R1, C2, C4, C5), a
// 7 s slowdown (C6), and the ~1 s stall at every stream arm on three titles.
// This is DEFECT E (Starfield, R166): a log write under the mutex the render
// thread takes. R166 fixed it in the present gate only; this fixes it for
// every line, at the one place every line passes through.
//
// info / warn / error now POST the line to the log queue (log_queue.hpp): a
// lock-free copy into a ring, no wait, no I/O. The queue's worker thread writes
// it to ReShade's log. A slow disk now delays our log, never a frame; a full
// ring drops the line and counts it.
//
// When the worker is not running - DllMain, ReShade's add-on load / unload
// cycles before the first swap chain, after the game device is destroyed -
// the line is written directly, as before. Those windows are not on a game
// frame, and no thread of ours may be started in them.
//
// *_direct always writes now; the queue's worker uses them.
#include <reshade.hpp>

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "diag.hpp"
#include "log_queue.hpp"

namespace mgpu::diag
{
// THE FILE IS KEPT SMALL (MGPU Link, 2026-12-07). The lines the old bridge wrote for its own faults are written again
// and again while a game runs: ReShade.log grew by about 11 MiB an hour (16.8 MiB after an hour and a half of Crimson
// Desert), 80% of it these lines. Every info line passes here, so it is done here, by the line's tag ("[MGPU][R167]"):
// the first 40 lines of a tag are written as before; after that at most one a minute. Not held back: warnings and
// errors, lines with no such tag, and the tags that say what happened once ([LINK], [PTR], [U15], [IN], [HL-REC]).
// LogFull=1 in mgpu.ini writes every line again. No lock: a table of atomics, the tag's hash its key.
namespace
{
std::atomic<int> g_full{0};
struct tag_slot { std::atomic<uint32_t> key; std::atomic<uint32_t> n; std::atomic<unsigned long long> at; };
tag_slot g_tags[256];
const uint32_t kFirst = 40u;
const unsigned long long kEveryMs = 60000ull;

// 0: written. 1: left out. 2: written, and the limit begins with it (tag_out is filled).
int limited(const char *line, char *tag_out, size_t tag_n)
{
    if (g_full.load(std::memory_order_relaxed) != 0 || line == nullptr || strncmp(line, "[MGPU][", 7) != 0) return 0;
    const char *t = line + 7;
    const char *e = strchr(t, ']');
    if (e == nullptr || e == t || e - t > 15) return 0;
    const size_t len = static_cast<size_t>(e - t);
    static const char *const keep[] = { "LINK", "PTR", "U15", "IN", "HL-REC", "LOG" };
    for (const char *k : keep)
        if (strlen(k) == len && strncmp(t, k, len) == 0) return 0;
    uint32_t h = 2166136261u;
    for (const char *p = t; p < e; ++p) h = (h ^ static_cast<unsigned char>(*p)) * 16777619u;
    if (h == 0u) h = 1u;
    for (unsigned i = 0u; i < 8u; ++i)
    {
        tag_slot &s = g_tags[(h + i) & 255u];
        uint32_t have = s.key.load(std::memory_order_relaxed);
        if (have == 0u && s.key.compare_exchange_strong(have, h, std::memory_order_relaxed)) have = h;
        if (have != h) continue;
        const uint32_t n = s.n.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n < kFirst) return 0;
        const unsigned long long now = GetTickCount64();
        if (n == kFirst)
        {
            s.at.store(now, std::memory_order_relaxed);
            if (tag_out != nullptr && tag_n > len) { memcpy(tag_out, t, len); tag_out[len] = 0; }
            return 2;
        }
        if (now - s.at.load(std::memory_order_relaxed) < kEveryMs) return 1;
        s.at.store(now, std::memory_order_relaxed);
        return 0;
    }
    return 0;   // no place for this tag: written
}
}

void set_full(int on) { g_full.store(on != 0 ? 1 : 0, std::memory_order_relaxed); }

void info_direct (const char *line) { reshade::log::message(reshade::log::level::info, line); }
void warn_direct (const char *line) { reshade::log::message(reshade::log::level::warning, line); }
void error_direct(const char *line) { reshade::log::message(reshade::log::level::error, line); }

void info(const char *line)
{
    char tag[20] = "";
    const int l = limited(line, tag, sizeof tag);
    if (l == 1) return;
    if (mgpu::lq::running()) mgpu::lq::post(mgpu::lq::TO_INFO, line);
    else info_direct(line);
    if (l == 2)
    {
        char note[220];
        snprintf(note, sizeof note, "[MGPU][LOG] from here on a line tagged [%s] is written at most once a minute, to keep this file "
                 "small. LogFull=1 in mgpu.ini writes them all.", tag);
        if (mgpu::lq::running()) mgpu::lq::post(mgpu::lq::TO_INFO, note);
        else info_direct(note);
    }
}

void warn(const char *line)
{
    if (mgpu::lq::running()) mgpu::lq::post(mgpu::lq::TO_WARN, line);
    else warn_direct(line);
}

void error(const char *line)
{
    if (mgpu::lq::running()) mgpu::lq::post(mgpu::lq::TO_ERROR, line);
    else error_direct(line);
}
}
