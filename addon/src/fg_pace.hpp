// MGPU Bridge - R372 (0.5.1 discovery): pacing rules for FrameGen=4, as pure logic.
//
// WHY A HEADER WITH NO WINDOWS AND NO D3D IN IT. The rules below decide WHEN each frame of
// a pair is shown. They are arithmetic on one clock, so they are written against three
// callbacks (now, wait_until, present) and can be run against a simulated game on any
// compiler: tests/fg_pace_test.cpp does that. fg_gpu1.cpp supplies the real callbacks.
//
// All times are MILLISECONDS on the caller's clock. A "pair" is the frames one real frame
// brings: n_gen in-between frames (index 0..n_gen-1, in scene order) and then the real one
// (index n_gen).
//
// THE RULES (key FGPace; chosen by the caller):
//   pair_relative  the 0.5.1 rule generalised to n in-between frames: frame i at
//                  t0 + i*step, the real frame at t0 + n*step. With n = 1 and
//                  step = half the hand-over interval this IS the 0.5.1 schedule; with
//                  n > 1 it is the per-pair rule of davidm71's fork (DLSSG2) and of
//                  N01950's PR (relative mode).
//   pair_clock     one tick grid; for each tick the frame nearest in SCENE time is shown.
//                  The grid FOLLOWS the real frames (slow average of the delay between a
//                  frame's scene time and its hand-over, plus a cushion), so a late tick
//                  carries on from where it is instead of restarting. Design: davidm71,
//                  fork branch fps-hud, src/fg_clock.hpp (FC1, MIT, derived from this
//                  project). Rewritten here against this module's types; credit Dave.
//   pair_absolute  a clock anchored at the first pair that advances by the source interval
//                  and re-anchors when a pair is more than one interval late. Design:
//                  N01950's PR "non-native frame generation" (DisplayPace). COMPARE ONLY:
//                  its phase against the hand-overs is not controlled (it depends on how the
//                  source interval moved since the anchor), which is what the test shows.
//
// scene_clock estimates each real frame's SCENE time from what the stream already knows:
// how many game frames passed since the previous evaluated frame (the R87 count the
// consumer hands fg::record). A real frame that is 3 game frames after the last one is
// placed 3 units later than one that is 2 after - so on a source the neural card samples
// unevenly, pair_clock shows motion at the right speed.
#pragma once

#include <cmath>

namespace mgpu
{
namespace fgpace
{

struct scene_clock
{
    double c_last = 0.0;      // scene time of the previous real frame
    double ema_dt = 0.0;      // hand-over interval, slow
    double ema_el = 0.0;      // elapsed game frames per evaluated frame, slow
    bool   have = false;
    void reset() { have = false; c_last = 0.0; ema_dt = 0.0; ema_el = 0.0; }

    // t0: this hand-over; dt_ms: time since the previous hand-over (<= 0 = unknown);
    // el: game frames since the previous evaluated frame (>= 1; R87's count).
    // Out: c = this real frame's scene time, span = scene time since the previous one.
    void next(double t0, double dt_ms, double el, double &c, double &span)
    {
        if (!(el >= 1.0)) el = 1.0;
        if (el > 16.0) el = 16.0;
        const bool usable = (dt_ms > 1.0 && dt_ms < 250.0);
        if (!have || !usable)
        {
            // first pair, or a stall (pause, loading): start again from the hand-over
            ema_dt = usable ? dt_ms : (ema_dt > 0.0 ? ema_dt : 16.0);
            ema_el = el;
            span = ema_dt;
            c = t0;
            c_last = c;
            have = true;
            return;
        }
        ema_dt += (dt_ms - ema_dt) / 16.0;
        ema_el += (el - ema_el) / 16.0;
        const double per_game_frame = (ema_el > 0.0) ? ema_dt / ema_el : ema_dt;
        span = el * per_game_frame;
        c = c_last + span;
        // Never let the estimate run ahead of the hand-over that carries the frame: a frame
        // cannot have been rendered after it was handed over.
        if (c > t0) c = t0;
        c_last = c;
    }
};

template <class Wait, class Present>
bool pair_relative(double t0, double step, unsigned n_gen, Wait wait_until, Present present)
{
    for (unsigned i = 0; i < n_gen; ++i)
    {
        if (i > 0u && step > 0.0) wait_until(t0 + step * (double)i);
        if (!present(i)) return false;
    }
    if (n_gen > 0u && step > 0.0) wait_until(t0 + step * (double)n_gen);
    return present(n_gen);
}

struct clock_state
{
    double next_tick = 0.0;   // when the next frame is due
    double L = 0.0;           // scene time -> display time, followed slowly
    double jit = 0.0;         // how much the hand-over wobbles around L
    bool   have = false;
    unsigned long long shown = 0, late = 0, gaps = 0, skipped = 0, rebases = 0;
    double err_sum = 0.0;     // |scene time shown - scene time wanted|
    double cushion = 0.0;
    void reset() { have = false; next_tick = 0.0; L = 0.0; jit = 0.0; }
    void clear_counts() { shown = late = gaps = skipped = rebases = 0; err_sum = 0.0; }
};

// c[0..M-1]: scene times in order, c[M-1] the real frame's. span: scene time since the
// previous real frame. t0: the hand-over. P: the tick. Every frame index that is shown goes
// through present(j); the real frame (M-1) is always shown. Returns false if a present failed.
template <class Now, class Wait, class Present>
bool pair_clock(clock_state &st, double P, double t0, double span, const double *c, unsigned M,
                Now now, Wait wait_until, Present present)
{
    if (M == 0u || !(P > 0.0)) return true;
    const unsigned N = M - 1u;
    // The delay the per-pair schedule would have for the first frame of this pair.
    const double base = (t0 - c[M - 1u]) + span * (double)N / (double)(N + 1u);
    if (!st.have) { st.L = base; st.jit = P * 0.25; }
    else
    {
        const double d = base - st.L;
        st.L += d / 8.0;
        st.jit += (std::fabs(d) - st.jit) / 16.0;
    }
    double cushion = 2.0 * st.jit;
    if (cushion < P * 0.5) cushion = P * 0.5;
    if (cushion > P * 2.0) cushion = P * 2.0;
    st.cushion = cushion;
    const double Lc = st.L + cushion;

    double t = now();
    const double first_ideal = c[0] + Lc;
    const double start = (t > first_ideal) ? t : first_ideal;
    if (!st.have || st.next_tick < t - 4.0 * P || st.next_tick > start + 4.0 * P)
    {
        if (st.have) ++st.rebases;   // after a stall: start the grid again
        st.next_tick = start;
        st.have = true;
    }

    unsigned idx = 0u;
    int empty = 0;
    while (idx < M)
    {
        t = now();
        if (t > st.next_tick + P * 0.5) { ++st.late; st.next_tick = t; }   // late: carry on from now
        const double want = st.next_tick - Lc;
        if (c[idx] - want > P * 0.5)
        {
            // nothing to show yet for this tick: leave it empty (bounded)
            ++st.gaps;
            st.next_tick += P;
            if (++empty > 8) { st.next_tick = c[idx] + Lc; empty = 0; ++st.rebases; }
            continue;
        }
        empty = 0;
        unsigned j = idx;   // the frame nearest to what this tick should show, never back in time
        while (j + 1u < M && std::fabs(c[j + 1u] - want) <= std::fabs(c[j] - want)) ++j;
        wait_until(st.next_tick);
        if (!present(j)) return false;
        st.err_sum += std::fabs(c[j] - want);
        st.skipped += (unsigned long long)(j - idx);
        ++st.shown;
        idx = j + 1u;
        st.next_tick += P;
    }
    return true;
}

struct abs_state
{
    double clock = 0.0;
    bool   have = false;
    unsigned long long pairs = 0, resync = 0;
    void reset() { have = false; clock = 0.0; }
    void clear_counts() { pairs = 0; resync = 0; }
};

template <class Now, class Wait, class Present>
bool pair_absolute(abs_state &st, double src, unsigned n_gen, Now now, Wait wait_until, Present present)
{
    const double t = now();
    if (!st.have) { st.clock = t; st.have = true; }
    if (src > 0.0 && t > st.clock + src) { st.clock = t; ++st.resync; }
    const double real_t = st.clock;
    ++st.pairs;
    for (unsigned i = 0; i < n_gen; ++i)
    {
        wait_until(real_t - src * (double)(n_gen - i) / (double)(n_gen + 1u));
        if (!present(i)) return false;
    }
    wait_until(real_t);
    if (!present(n_gen)) return false;
    st.clock += src;
    return true;
}

// ---- U1 (FGPace=4, local build): the frames of a pair on the display's own refresh grid ----
// The rules above time a pair from its hand-over, on the hand-over's own clock. On a display with a fixed refresh the
// picture is shown on the DISPLAY's clock: two frames presented inside one refresh show one of them, a refresh with no
// new frame repeats the last. This rule gives every frame one refresh of its own:
//   - a slot is one refresh; slot times are vb + (k + phase) * P (vb = a vblank, P = the period, both from DWM);
//   - a pair's frames take consecutive slots; the next pair carries on from the slot after the last one used;
//   - a pair that arrives after that slot has passed starts at the first slot from now (the refreshes in between are
//     counted as empty: the display repeated a frame there, nothing can be shown that does not exist yet);
//   - a pair whose first slot is two refreshes or more after its hand-over t0 (the source is faster than the display,
//     so pairs queue behind each other) has its oldest in-between frame(s) left out: it then takes fewer slots and the
//     delay comes back under two refreshes. Without this the queue ends in a whole pair being replaced by the next.
// The real frame of every pair is always shown. present(j): j < M-1 = in-between frame j, j == M-1 = the real frame.
struct slot_state
{
    double next = 0.0;        // the slot after the last one used
    bool   have = false;
    unsigned long long pairs = 0, frames = 0, empty = 0, dropped = 0, late_pairs = 0, unpaced = 0;
    double lead_sum = 0.0, lead_max = 0.0;   // hand-over -> the pair's first slot, ms
    double last_lead = 0.0;   // U9: the lead of the pair shown last (what FGFit steers towards its target)
    double drop_at = 2.0;     // U9: in-between frames are left out once the lead reaches this many refreshes (2 as built first)
    void reset() { have = false; next = 0.0; }
    void clear_counts() { pairs = frames = empty = dropped = late_pairs = unpaced = 0; lead_sum = lead_max = 0.0; }
};

template <class Now, class Wait, class Present>
bool pair_slots(slot_state &st, double vb, double P, double phase, double t0, unsigned M, Now now, Wait wait_until, Present present)
{
    if (M == 0u) return true;
    ++st.pairs;
    if (!(P > 1.0) || !(vb > 0.0))
    {   // the display's clock is not known: every frame at once, as FGPace=0 does
        ++st.unpaced; st.have = false;
        for (unsigned j = 0; j < M; ++j) { if (!present(j)) return false; ++st.frames; }
        return true;
    }
    if (!(phase >= 0.0)) phase = 0.0;
    if (phase > 0.95) phase = 0.95;
    const double t = now();
    const double g0 = vb + phase * P;
    double first = g0 + std::ceil((t - g0) / P) * P;   // the first slot that is not in the past
    unsigned skip = 0u;
    if (st.have && st.next > t - 8.0 * P && st.next < t + 8.0 * P)
    {
        const double cont = g0 + std::floor((st.next - g0) / P + 0.5) * P;   // the slot after the previous pair, on this grid
        if (cont > first + 0.5 * P) first = cont;
        else if (cont < first - 0.5 * P)
        {
            st.empty += (unsigned long long)((first - cont) / P + 0.5);
            ++st.late_pairs;
        }
    }
    if (!(t0 > 0.0) || t0 > t) t0 = t;
    const double da = (st.drop_at >= 2.0 && st.drop_at <= 6.0) ? st.drop_at : 2.0;
    if (first - t0 >= da * P)
    {   // the pair has waited: it gives up in-between frames, oldest first, never the real one
        const double over = (first - t0) / P - (da - 1.0);
        skip = (over > 0.0) ? (unsigned)over : 0u;
        if (skip > M - 1u) skip = M - 1u;
    }
    st.dropped += skip;
    const double lead = first - t0;
    st.lead_sum += lead; if (lead > st.lead_max) st.lead_max = lead; st.last_lead = lead;
    for (unsigned j = skip; j < M; ++j)
    {
        wait_until(first + (double)(j - skip) * P);
        if (!present(j)) return false;
        ++st.frames;
    }
    st.next = first + (double)(M - skip) * P;
    st.have = true;
    return true;
}

// ---- U8 (FGFit=1, local build): how many frames a pair gets = the display refreshes its game time covers ----
// The multiplier stops being one number. Every pair is given a whole number of display slots: the game time it covers
// (followed slowly, so one late frame does not change the count) divided by the refresh period, rounded, with the
// rounding error carried to the next pair. At 40 game frames/s on 120 Hz every pair gets 3; at 47 they alternate 3 and
// 2; at 33 they alternate 4 and 3. The generator is then asked for exactly that many in-between frames (total - 1), at
// their own places in the pair, so nothing is made that is not shown and no refresh is left without a frame.
// dt_ms: time since the previous recorded pair. el: game frames it covers. P: refresh period (<= 0: not known).
struct fit_state
{
    double acc = 0.0, ema = 0.0;
    bool   have = false;
    void reset() { acc = 0.0; ema = 0.0; have = false; }
    // nudge (U9): display slots added to this pair's share, from how far the shown pairs' lead is from its target
    unsigned total(double dt_ms, double el, double P, unsigned max_total, double nudge = 0.0)
    {
        if (max_total < 1u) max_total = 1u;
        const unsigned plain = (max_total < 3u) ? max_total : 3u;
        if (!(P > 0.0)) return plain;
        if (!(el >= 1.0)) el = 1.0;
        if (el > 8.0) el = 8.0;
        const double pf = dt_ms / el;                      // one game frame, ms
        if (!(pf > 3.0 && pf < 100.0)) { have = false; return plain; }   // a stall, or the first pair
        if (!have) { ema = pf; acc = 0.0; have = true; }
        else ema += (pf - ema) / 16.0;
        if (nudge > 0.5) nudge = 0.5;
        if (nudge < -0.5) nudge = -0.5;
        acc += ema * el / P + nudge;
        double n = std::floor(acc + 0.5);
        if (n < 1.0) n = 1.0;
        if (n > (double)max_total) n = (double)max_total;
        acc -= n;
        if (acc > 1.0) acc = 1.0;
        if (acc < -1.0) acc = -1.0;
        return (unsigned)n;
    }
};

// ---- U10 (FGPace=5, local build): a display that refreshes when a frame arrives (VRR / G-SYNC) ----
// On such a display there is no grid to hit: a frame is on screen from the moment it is presented until the next one.
// So the pair's frames are spread EVENLY over the time the pair covers, and the pairs follow each other without a seam:
//   - `base` is when the previous pair's real frame was due. This pair's frame j is due at base + (j + 1) * span / M,
//     its real frame at base + span. span is the time since the previous hand-over (optionally pulled towards its slow
//     average), so the real frames are shown the way they were handed over, a fixed delay later;
//   - that delay is steered slowly so a pair is here `target` ms before its first frame is due (target: given, or four
//     times the wobble measured, 3..12 ms). A pair that arrives after that moment starts at once: in-between frames a
//     whole step overdue are left out, the rest of the lateness moves the clock;
//   - no two frames closer than Pmin (the display's fastest refresh, with a margin): a frame due sooner is held.
// present(j): j < M - 1 = in-between frame j, j == M - 1 = the real frame. The real frame is always shown.
struct vrr_state
{
    double base = 0.0;        // when the previous pair's real frame was due
    double last = 0.0;        // when the last frame was presented
    double ema = 0.0;         // the hand-over interval, slow (only used when smooth > 0)
    double lead_avg = 0.0, wobble = 0.0;   // the lead followed slowly, and how far single pairs are from it
    bool   have = false;
    double lead_cfg = 0.0;    // the cushion asked for, ms (<= 0: four times the wobble, 3..12 ms)
    double smooth = 0.0;      // 0 = a pair covers exactly its hand-over interval, 1 = the slow average of it
    unsigned long long pairs = 0, frames = 0, late_pairs = 0, held = 0, rebases = 0, slips = 0, unpaced = 0, skipped = 0, pulled = 0, unfit_pairs = 0;
    double late_sum = 0.0, late_max = 0.0, lead_sum = 0.0, lead_min = 0.0, lead_max = 0.0, target_sum = 0.0;
    double gap_sum = 0.0, gap_sq = 0.0, gap_min = 0.0, gap_max = 0.0;   // between two frames as presented
    unsigned long long gaps = 0, gaps_long = 0;                         // gaps_long: more than 1.5 x the pair's own step
    unsigned long long lead_n = 0;
    double last_target = 0.0;
    void reset() { have = false; base = 0.0; last = 0.0; ema = 0.0; lead_avg = 0.0; wobble = 0.0; }
    void clear_counts()
    {
        pairs = frames = late_pairs = held = rebases = slips = unpaced = skipped = pulled = unfit_pairs = 0;
        late_sum = late_max = lead_sum = lead_min = lead_max = target_sum = 0.0;
        gap_sum = gap_sq = gap_min = gap_max = 0.0; gaps = gaps_long = 0; lead_n = 0;
    }
};

template <class Now, class Wait, class Present>
bool pair_vrr(vrr_state &st, double t0, double dt_ms, unsigned M, double Pmin, Now now, Wait wait_until, Present present)
{
    if (M == 0u) return true;
    ++st.pairs;
    double t = now();
    if (!(t0 > 0.0) || t0 > t) t0 = t;
    if (!(Pmin > 0.0)) Pmin = 0.0;
    auto show = [&](unsigned j, double due, double step) -> bool
    {
        if (st.last > 0.0 && Pmin > 0.0 && due < st.last + Pmin) { due = st.last + Pmin; ++st.held; }
        wait_until(due);
        const double tt = now();
        if (!present(j)) return false;
        ++st.frames;
        if (st.last > 0.0)
        {
            const double gap = tt - st.last;
            if (gap > 0.0 && gap < 250.0)
            {
                st.gap_sum += gap; st.gap_sq += gap * gap;
                if (st.gaps == 0ull || gap < st.gap_min) st.gap_min = gap;
                if (gap > st.gap_max) st.gap_max = gap;
                ++st.gaps;
                if (step > 0.0 && gap > 1.5 * step) ++st.gaps_long;
            }
        }
        st.last = (tt > due) ? tt : due;
        return true;
    };
    if (!(dt_ms > 2.0 && dt_ms < 250.0))
    {   // the first pair, or a stall (pause, loading): its frames one after the other, and the clock starts again
        ++st.unpaced; st.have = false;
        for (unsigned j = 0; j < M; ++j) if (!show(j, now(), 0.0)) return false;
        return true;
    }
    if (!(st.ema > 0.0)) st.ema = dt_ms;
    else
    {   // one long or short pair moves the average by a quarter of itself at most
        double d = dt_ms;
        if (d > 1.25 * st.ema) d = 1.25 * st.ema;
        if (d < 0.80 * st.ema) d = 0.80 * st.ema;
        st.ema += (d - st.ema) / 8.0;
    }
    double sm = st.smooth; if (!(sm > 0.0)) sm = 0.0; if (sm > 1.0) sm = 1.0;
    // a pair far from the average (a hitch, a change of rate) is taken as it is: the average is not the truth there
    if (std::fabs(dt_ms - st.ema) > 0.2 * st.ema) sm = 0.0;
    const double span = dt_ms + sm * (st.ema - dt_ms);
    const double step = span / (double)M;
    double target = st.lead_cfg;
    if (!(target > 0.0))
    {
        target = 4.0 * st.wobble;
        if (target < 3.0) target = 3.0;
        if (target > 12.0) target = 12.0;
    }
    if (target > span) target = span;
    st.last_target = target; st.target_sum += target;
    if (!st.have || st.base < t0 - 2.0 * span - 20.0 || st.base > t0 + 2.0 * span + 20.0)
    {
        if (st.have) ++st.rebases;
        st.base = t0 + target - step;   // this pair's first frame `target` after its hand-over
        st.lead_avg = target;
        st.have = true;
    }
    double lead = (st.base + step) - t0;   // > 0: the pair was here before its first frame was due
    st.lead_sum += lead;
    if (st.lead_n == 0ull || lead < st.lead_min) st.lead_min = lead;
    if (st.lead_n == 0ull || lead > st.lead_max) st.lead_max = lead;
    ++st.lead_n;
    {
        const double d = lead - st.lead_avg;
        st.lead_avg += d / 16.0;
        st.wobble += (std::fabs(d) - st.wobble) / 32.0;
    }
    if (lead > target + 0.75 * span)
    {   // far more in hand than asked for (the clock ran ahead of the hand-overs): that is only delay - take it back at once
        st.base -= lead - (target + 0.75 * span);
        lead = target + 0.75 * span;
        ++st.pulled;
    }
    unsigned skip = 0u;
    // U17: a pair whose frames clearly do not fit at the shortest spacing (a pair much shorter than the count was
    // chosen for) shows fewer of them, each still at ITS OWN moment; the oldest in-between frames are the ones left
    // out. A pair only a little short is held as before: the next longer pair takes the delay back. What must not
    // happen is a count that is too high pair after pair (vrr_count below is what prevents it): the delay then grew
    // and was given back in one step when a frame was finally dropped - on a fast pan, a small jump forward a couple
    // of times a second (measured 2026-11-21 23:19, game 40 fps, ceiling 118).
    if (Pmin > 0.0 && M >= 2u && step < Pmin * 0.85)
    {
        unsigned fit = (unsigned)(span / Pmin);
        if (fit < 1u) fit = 1u;
        if (fit < M) { skip = M - fit; st.skipped += skip; ++st.unfit_pairs; }
    }
    if (lead < 0.0)
    {   // late. In-between frames whose moment has passed by a whole step are left out (oldest first, never the real
        // frame), so the delay does not pile up; what is left of the lateness moves the clock.
        ++st.late_pairs; st.late_sum += -lead; if (-lead > st.late_max) st.late_max = -lead;
        unsigned ls = (unsigned)(-lead / step);
        if (ls > M - 1u) ls = M - 1u;
        st.base += -lead - step * (double)ls;
        if (ls > skip) { st.skipped += ls - skip; skip = ls; }
        lead = 0.0;
    }
    {   // towards the cushion: quicker when it is short than when it is long
        const double err = target - lead;
        st.base += (err > 0.0 ? 0.20 : 0.08) * err;
    }
    for (unsigned j = skip; j < M; ++j)
    {
        const double due = st.base + step * (double)(j + 1u);
        // an in-between frame that the shortest spacing would hold back by more than a whole step is left out instead:
        // a source faster than the display then loses a frame here and there, and the pairs do not queue up
        if (j + 1u < M && Pmin > 0.0 && st.last > 0.0 && st.last + Pmin - due > step) { ++st.skipped; continue; }
        if (!show(j, due, step)) return false;
    }
    st.base += span;
    if (Pmin > 0.0 && st.last - st.base > 3.0 * Pmin) { st.base = st.last - Pmin; ++st.slips; }   // held frames ran the clock behind
    return true;
}

// U10: how many frames a pair gets on such a display = as many as fit at Pcap apart (the shortest spacing allowed),
// never more than max_total. The time not used by a whole frame is carried, so a game a little faster than
// max_total frames allow gives up one in-between frame now and then instead of running every pair one short.
struct vrr_fit
{
    double acc = 0.0, ema = 0.0;
    bool   have = false;
    void reset() { acc = 0.0; ema = 0.0; have = false; }
    unsigned total(double dt_ms, double el, double Pcap, unsigned max_total)
    {
        if (max_total < 1u) max_total = 1u;
        if (!(Pcap > 0.0)) return max_total;
        if (!(el >= 1.0)) el = 1.0;
        if (el > 8.0) el = 8.0;
        const double pf = dt_ms / el;                      // one game frame, ms
        if (!(pf > 3.0 && pf < 100.0)) { have = false; return max_total; }   // a stall, or the first pair
        if (!have) { ema = pf; acc = 0.0; have = true; }
        else ema += (pf - ema) / 16.0;
        acc += ema * el / Pcap;
        double n = std::floor(acc);
        if (n < 1.0) n = 1.0;
        if (n > (double)max_total) n = (double)max_total;
        acc -= n;
        if (acc > 0.999) acc = 0.999;                      // room that was not used is not saved up
        if (acc < 0.0) acc = 0.0;
        return (unsigned)n;
    }
};

// U17: how many frames a pair gets on such a display: as many as fit over the pair's time at the shortest spacing.
// The pair's time is followed slowly (one short pair does not change the count), nothing is carried from pair to pair,
// and the count only changes when the average has clearly crossed a boundary (1% down, 3% up), so a game that sits
// near one does not flip between two counts. Every frame then has room to be shown at its own moment: with 40 game
// frames a second on a 120 Hz display that is 2 (the in-between frame at the middle), with 39 it is 3.
// The first cut (vrr_fit above) carried the unused remainder forward; that gave a pair a third frame it had no room
// for, each frame was held back a little more than the last, and the debt was paid in one visible step.
// dt_ms: time since the previous recorded pair (<= 0 or a stall: not known -> 2, one in-between frame).
struct vrr_count
{
    double ema = 0.0;
    unsigned cur = 0u;
    bool have = false;
    void reset() { ema = 0.0; cur = 0u; have = false; }
    unsigned pick(double dt_ms, double Pmin, unsigned max_total)
    {
        if (max_total < 1u) max_total = 1u;
        if (!(Pmin > 0.0)) return max_total;
        if (!(dt_ms > 3.0 && dt_ms < 250.0)) { have = false; cur = 0u; return (max_total < 2u) ? max_total : 2u; }
        if (!have) { ema = dt_ms; have = true; cur = 0u; }
        else ema += (dt_ms - ema) / 16.0;
        const double r = ema / Pmin;                     // frames that fit over the average pair
        double n = (double)cur;
        if (cur == 0u) n = std::floor(r / 1.02);
        else if (r < n * 1.01) n = std::floor(r / 1.01);
        else if (r >= (n + 1.0) * 1.03) n = std::floor(r / 1.03);
        if (n < 1.0) n = 1.0;
        if (n > (double)max_total) n = (double)max_total;
        cur = (unsigned)n;
        return cur;
    }
};

// ---- R390 (FGLimit=1): never ask the display for more frames than it shows ----
// Marcelo's shape (2026-11-15): the REAL frame of every pair is always shown; an in-between frame is shown only
// when the display has a free refresh slot for it. Nothing is switched off: at 56 evaluated frames/s on a 59 Hz
// display the result is 56 real + about 3 in-between frames per second.
// One count of display slots: each pair adds the slots that passed since the previous pair (its hand-over
// interval / the refresh period); the real frame spends one, each in-between frame shown spends one. Both numbers
// are measured on the machine (hand-over interval, the display's own period), nothing is tuned to a rig.
struct limit_state
{
    double slots = 0.0;                 // display slots not yet used (may be a fraction; never banks more than one)
    unsigned long long pairs = 0, gen_shown = 0, gen_held = 0, real_only = 0;
    void reset() { slots = 0.0; }
    void clear_counts() { pairs = gen_shown = gen_held = real_only = 0; }
    // span_ms: time since the previous pair was handed over. refresh_ms: the display period (<= 0 = not known:
    // nothing is held back). n_gen: in-between frames this pair has. Returns how many of them to show.
    unsigned allow(double span_ms, double refresh_ms, unsigned n_gen)
    {
        ++pairs;
        if (!(refresh_ms > 0.0) || !(span_ms > 0.0)) { gen_shown += n_gen; return n_gen; }
        double add = span_ms / refresh_ms;
        if (add > 8.0) add = 8.0;                       // a stall is not a store of slots
        slots += add;
        slots -= 1.0;                                   // the real frame, always
        unsigned show = 0;
        while (show < n_gen && slots >= 1.0) { slots -= 1.0; ++show; }
        if (slots > 1.0) slots = 1.0;                   // one spare slot at most is carried to the next pair
        if (slots < -1.0) slots = -1.0;                 // a source faster than the display does not run up a debt
        gen_shown += show; gen_held += (n_gen - show);
        if (show == 0u && n_gen != 0u) ++real_only;
        return show;
    }
};

// Which of a pair's n in-between frames (0-based, in time order) is the k-th of `show` shown ones: spread evenly,
// so one of three is the middle one and two of three are the outer two.
inline unsigned limit_pick(unsigned n, unsigned show, unsigned k)
{
    if (n == 0u || show == 0u) return 0u;
    if (show >= n) return (k < n) ? k : n - 1u;
    unsigned i = (unsigned)(((double)k + 0.5) * (double)n / (double)show);
    return (i < n) ? i : n - 1u;
}

// ---- R391 (FGFill=1): in-between frames = the game frames the evaluated frame skipped ----
// `el` is the count the stream already hands fg::record: game frames since the previous evaluated frame (R87).
// A step of 1 has nothing to fill, 2 gets one frame at 1/2, 3 gets two at 1/3 and 2/3. The screen then shows one
// frame per GAME frame and every evaluated frame is kept - no stride, the game is never asked to slow down.
inline unsigned fill_count(float el, unsigned max_gen)
{
    if (!(el >= 1.0f)) return 0u;
    unsigned steps = (unsigned)(el + 0.5f);
    if (steps < 1u) steps = 1u;
    unsigned n = steps - 1u;
    return (n > max_gen) ? max_gen : n;
}


// ---- R391b (FGFill): how many of a pair's in-between frames fit before its real frame ----
// The pair starts at its hand-over (a new neural frame is never made to wait for the pair before it) and its real
// frame is shown no later than cap_ms after the hand-over - the landed rule's own hold, half the hand-over interval.
// The frames are step_ms apart; the ones that do not fit are not shown, the oldest first.
// History: R391 / R391a delayed a pair's start to keep frames in order ("start later"); taken out, Marcelo 2026-11-15.
inline unsigned fill_fit(double cap_ms, double step_ms, unsigned n)
{
    if (n == 0u || !(step_ms > 0.0) || !(cap_ms > 0.0)) return n;
    const double fit = std::floor(cap_ms / step_ms + 0.5);
    return (fit <= 0.0) ? 0u : ((fit >= (double)n) ? n : (unsigned)fit);
}

// ---- R395 (FGDisplayCheck=1): frame generation only while the display can show its frames ----
// Marcelo 2026-11-15 04:14: when the display cannot show 2x, frame generation goes OFF (real frames only) - "I would
// rather it read as broken than people see the stutter" (the 60 Hz case, L7a). The limiter (R390) was the other
// answer; simulated and judged worse.
// Fed once per EVALUATED neural frame (also the ones whose set was busy: those are the 60 Hz case's own symptom, so
// the hand-over rate would hide it). Decides every 90 frames (the first time after 45) and holds:
//   on  -> lower the multiplier while (multiplier x neural rate) is more than 3% above the display; below 2x = OFF.
//          One step up when the next multiplier has 5% of room.
//   off -> the neural rate is now WITHOUT the generator's own cost, so "2x fits within 10%" is only a reason to
//          TRY: switch on, and the next decision (made on the rate with the generator running) keeps it or not.
//          A try that fails is not repeated until the neural rate has moved by more than 10%.
// refresh_ms 0 (not known) or asked < 2: nothing is decided, m stays as it is.
struct display_gate
{
    unsigned m = 0u;            // 0 = not decided (as asked), 1 = frame generation off, 2.. = this multiplier at most
    double avg_ms = 0.0;        // evaluated-frame interval, followed slowly
    unsigned n = 0u, first = 45u;
    bool trying = false;        // switched on from off; the next decision confirms it
    double tried_rate = 0.0;    // neural rate (off) of the last try that FAILED (0 = none)
    double try_rate = 0.0;
    unsigned long long to_off = 0, to_on = 0, lowered = 0, raised = 0, tries_failed = 0;
    void reset() { m = 0u; avg_ms = 0.0; n = 0u; first = 45u; trying = false; tried_rate = 0.0; try_rate = 0.0; }
    void clear_counts() { to_off = to_on = lowered = raised = tries_failed = 0; }
    unsigned allowed(unsigned asked) const { return (m == 0u || m > asked) ? asked : m; }   // 1 = off
    double rate() const { return (avg_ms > 0.0) ? 1000.0 / avg_ms : 0.0; }
    // true when the decision changed
    bool step(double dt_ms, double refresh_ms, unsigned asked)
    {
        if (dt_ms > 3.0 && dt_ms < 250.0) avg_ms = (avg_ms <= 0.0) ? dt_ms : avg_ms + (dt_ms - avg_ms) / 32.0;
        if (++n < first) return false;
        n = 0u; first = 90u;
        if (!(avg_ms > 0.0) || !(refresh_ms > 0.0) || asked < 2u) return false;
        const double r = 1000.0 / avg_ms, disp = 1000.0 / refresh_ms;
        const unsigned cur = allowed(asked);
        unsigned next = cur;
        if (cur >= 2u)
        {
            while (next >= 2u && (double)next * r > disp * 1.03) --next;
            if (next == cur && cur < asked && (double)(cur + 1u) * r <= disp * 0.95) next = cur + 1u;
            if (next < 2u)
            {
                next = 1u; ++to_off;
                if (trying) { tried_rate = try_rate; ++tries_failed; }
            }
            else if (next < cur) ++lowered;
            else if (next > cur) ++raised;
            if (trying && next >= 2u) tried_rate = 0.0;   // the try held
            trying = false;
        }
        else
        {
            const bool moved = tried_rate <= 0.0 || std::fabs(r - tried_rate) > 0.10 * tried_rate;
            if (2.0 * r <= disp * 1.10 && moved) { next = 2u; trying = true; try_rate = r; ++to_on; }
        }
        if (next == cur) return false;
        m = next;
        return true;
    }
};

}   // namespace fgpace
}   // namespace mgpu
