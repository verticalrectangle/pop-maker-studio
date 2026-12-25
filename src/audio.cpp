#include "audio.h"
#include "loudness.h"
#include "audio_fx.h"
#ifdef HAVE_PIPEWIRE
#include "audio_pw.h"
#endif

extern "C" {
#include "platform.h"
#if PMS_HAS_FFMPEG
#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
#endif
}

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#include "paths.h"

#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <functional>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <map>
#include <memory>

#include <unistd.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <fcntl.h>

// ── Transport ─────────────────────────────────────────────────────────────────

static std::atomic<size_t>  g_read_pos{0};       // master clock: frame * 2 @ 44100 Hz
static float                g_volume    = 1.f;

// ── Loop region ───────────────────────────────────────────────────────────────
// Bounds are in g_read_pos units (interleaved floats: frame*2) so the callback
// can wrap with integer math only. end==0 means no loop.
static std::atomic<bool>     g_loop_on{false};
static std::atomic<size_t>   g_loop_start{0};
static std::atomic<size_t>   g_loop_end{0};
static std::atomic<uint64_t> g_loop_cycles{0};

// ── Performance mode (low-latency duplex monitor/record) ─────────────────────
// While the mic is open (monitoring or recording), the playback-only device
// is swapped for ONE duplex device with small periods: input → gain/gate →
// summed straight into the output buffer inside the same callback. No ring
// between capture and playback, no second device clock — round trip is one
// input period + one output period (~6 ms at 128 frames) instead of the old
// two-device SPSC path (~40 ms). Pattern lifted from Alexis's silvertune
// companion (single ma_device_type_duplex @ 128-frame periods).
static ma_device         g_duplex;
static bool              g_duplex_init = false;
static bool              g_cap_init    = false;  // perf mode active (either backend)
static std::atomic<bool> g_perf_owns{false};     // the duplex device mixes; the normal one stays silent
static bool              g_perf_pw     = false;  // native PipeWire backend in use
static std::atomic<bool> g_monitor_on{false};
static std::atomic<bool> g_vmic_on{false};

// Monitor ring — SPSC: input block pushes the gated mic, output block drains
// it into the mix. On the miniaudio duplex backend both happen in the SAME
// callback (zero added latency); on the PipeWire backend the capture and
// playback streams tick the same graph clock, so the fill stays a constant
// one cycle (~3 ms) instead of drifting like the old two-device path.
static constexpr uint32_t MONR_N    = 1u << 15;   // 32768 floats ≈ 370 ms stereo
static constexpr uint32_t MONR_MASK = MONR_N - 1;
static float                 g_monr[MONR_N];
static std::atomic<uint32_t> g_monr_w{0}, g_monr_r{0};

// Capture ring — SPSC: duplex callback writes, audio_capture_drain (UI frame)
// reads. 2^21 floats ≈ 23.8 s stereo @ 44.1k; the writer drops samples when
// full rather than overwrite unread audio (the recorder drains every frame,
// so a full ring only happens in abandoned monitor-only runs).
static constexpr uint32_t CAP_N    = 1u << 21;
static constexpr uint32_t CAP_MASK = CAP_N - 1;
static float                 g_cap_ring[CAP_N];
static std::atomic<uint32_t> g_cap_w{0}, g_cap_r{0};

// Injected-capture ring — SPSC: an EXTERNAL capture thread writes
// (audio_capture_push — the iOS mic path), audio_capture_drain reads. It is a
// separate ring from g_cap_ring because that ring's producer is the duplex
// audio callback; two producers on one SPSC ring would race. 2^18 floats =
// 131072 stereo frames ≈ 2.97 s @ 44.1k — plenty for a per-frame drain.
// Overflow: REJECT NEWEST — post-resample frames that don't fit are dropped
// and counted (same don't-overwrite-unread policy as the native ring).
// Pure memory: works in PMS_HEADLESS builds with no device and no PipeWire.
static constexpr uint32_t INJ_N    = 1u << 18;
static constexpr uint32_t INJ_MASK = INJ_N - 1;
static float                 g_inj_ring[INJ_N];
static std::atomic<uint32_t> g_inj_w{0}, g_inj_r{0};
static std::atomic<uint64_t> g_inj_frames{0};   // post-resample frames accepted
static std::atomic<uint64_t> g_inj_dropped{0};  // post-resample frames rejected
// Linear-resampler carry (producer thread only): fractional source position
// past the last frame of the previous push, plus that frame for interpolation
// continuity across block boundaries.
static double g_inj_phase    = 0.0;
static float  g_inj_prev_l   = 0.f, g_inj_prev_r = 0.f;
static bool   g_inj_has_prev = false;
static double g_inj_rate     = 0.0;  // rate change ⇒ reset the carry
// Live input peak (0–1) of the most recent capture buffer — for a mic meter
// while monitoring, independent of whether anything is recording.
static std::atomic<float>    g_in_peak{0.f};

// Noise gate (silvertune companion port): leaky RMS² on the mono sum opens /
// closes a smoothed gain. Monitor audio is always gated when enabled; the
// recorded stream stays raw unless bake is on.
static std::atomic<bool> g_gate_on{true};
static std::atomic<bool> g_gate_bake{false};
static float             g_gate_energy = 1e-6f;   // audio thread only
static float             g_gate_gain   = 0.f;     // smoothed 0→1 gate state
static constexpr float GATE_THRESHOLD = 2e-5f;    // ~-47 dBFS RMS
static constexpr float GATE_ATTACK    = 0.9995f;  // ~21 ms attack
static constexpr float GATE_RELEASE   = 0.9999f;  // ~104 ms release

// "Hear effects": the record brick's audio FX chain applied to the MONITOR
// only (the take records dry; playback re-applies the same chain, so what
// you sing against is what the take becomes). UI thread builds/swaps the
// chain; the audio thread only loads the pointer once per block. Retired
// chains free after a grace period long enough for any in-flight block.
static std::atomic<bool>          g_mon_fx_on{false};
static std::atomic<AudioFXChain*> g_mon_chain{nullptr};
// When the chain is a windowed (seg) chain, the audio thread runs it through
// process_seg with the live transport position so coupled FX activate over
// their own spans exactly like playback/export (edge crossfades and all).
// g_mon_brick_start is the host record brick's timeline start (seconds), used
// to map the master clock into the brick's source time.
static std::atomic<bool>          g_mon_windowed{false};
static std::atomic<float>         g_mon_brick_start{0.f};
// Free-running monitor frame index for process_seg's seek detection. It only
// ever increments, so a PARKED playhead (static master clock) isn't mistaken
// for a per-block seek that would reset the effect every block — the window
// gating uses src_t (the live playhead), not this counter.
static int64_t                    g_mon_frame_ctr = 0;  // audio thread only

// Click-free device swaps: output ramps 0→1 over FADE_LEN frames after any
// device (re)start. Audio thread consumes; control thread arms via store(0).
static constexpr int       FADE_LEN = 1024;       // ~23 ms
static std::atomic<int>    g_fade_pos{FADE_LEN};

// Stall counter: the pulse shim delivers callbacks in bursts, so period-scale
// wall-clock gaps are normal and say nothing about dropped audio (verified:
// 143 "gaps" over a recording whose takes were sample-exact). Only a gap long
// enough to be an audible hole — graph stall, UI freeze, device hiccup — is
// worth counting. Reset on capture start, surfaced in the record panel.
static constexpr double      STALL_GAP_S = 0.050;
static std::atomic<uint32_t> g_xruns{0};
static double                g_last_cb_time = 0.0;  // audio thread only

// The output device can run for monitoring alone (hear the mic while the
// timeline is paused). The master clock advances and clips mix only while
// the transport is actually playing.
static std::atomic<bool>     g_transport{false};

// ── Per-clip source buffers ───────────────────────────────────────────────────

AudioPcm::~AudioPcm() { if (data) munmap(const_cast<float*>(data), size * sizeof(float)); }

struct SrcBuf {
    std::string path;
    // Set once, when the decode lands, and immutable afterwards, so ClipInfo
    // snapshots can hold the shared_ptr and read lock-free. Null until then,
    // and for good when the file has no readable audio.
    std::shared_ptr<const AudioPcm>    samples;
    std::shared_ptr<std::atomic<bool>> cancel;   // set when nothing wants the decode anymore
};
static std::atomic<int> g_decoding{0};

struct ClipInfo {
    int   track = 0;
    float tl_start, tl_end;
    float in_point, speed;
    float volume, pan;
    float fade_in, fade_out;
    PropTrack vol_keys, pan_keys;   // empty = use the static volume/pan
    std::shared_ptr<const AudioPcm> buf;            // null = not loaded
    AudioFXChain* chain = nullptr;  // live FX (DAW-style); owned by g_chain_reg
};

// ── Live chain registry ───────────────────────────────────────────────────────
// One stateful chain per (half, path, tl_start): state survives the per-frame
// snapshot republish, dies with the clip. UI thread only (under g_clip_mutex);
// retired chains free after a grace period since the audio thread may still
// be inside a block that loaded the old snapshot.
struct ChainSlot {
    AudioFXChain* chain = nullptr;
    uint64_t      hash  = 0;
    double        last_use = 0.0;
};
static std::map<std::string, ChainSlot> g_chain_reg;
static std::vector<std::pair<AudioFXChain*, double>> g_chain_retire;

static double mono_now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void chains_gc() {  // caller holds g_clip_mutex
    double now = mono_now();
    for (auto it = g_chain_reg.begin(); it != g_chain_reg.end(); ) {
        if (now - it->second.last_use > 1.0) {
            if (it->second.chain) g_chain_retire.push_back({it->second.chain, now});
            it = g_chain_reg.erase(it);
        } else ++it;
    }
    for (auto it = g_chain_retire.begin(); it != g_chain_retire.end(); ) {
        if (now - it->second > 0.25) {
            audio_fx_chain_free(it->first);
            it = g_chain_retire.erase(it);
        } else ++it;
    }
}

static std::mutex            g_clip_mutex;
static std::vector<SrcBuf>   g_src_bufs;   // guarded by g_clip_mutex

// Published clip snapshot. The mixer callback must never wait on the UI
// thread (a missed block is an audible silence splice — "static"), so the UI
// builds a fresh immutable snapshot each frame and publishes it with a
// pointer swap; the callback's lock hold is one shared_ptr copy.
static constexpr int AB_MAX = 8;   // max simultaneously-active bus bricks + direct
// One active bus brick in a published snapshot.
struct SnapBrick {
    int           track = 0;        // groups tracks > this
    float         start = 0.f, end = 0.f;
    AudioFXChain* chain = nullptr;  // owned by g_chain_reg
    float         gain  = 1.f;
    float         lat_s = 0.f;      // PDC read-ahead (seconds)
};
struct ClipSnapshot {
    std::vector<ClipInfo>  clips;      // Audio-track clips
    std::vector<ClipInfo>  vid_clips;  // Video-embedded audio
    std::vector<SnapBrick> bricks;     // bus bricks, ascending track
};
static std::mutex                          g_snap_mutex;
static std::shared_ptr<const ClipSnapshot> g_snap = std::make_shared<ClipSnapshot>();

// Current bus-brick config — written by audio_bus_bricks_update (UI thread,
// under g_clip_mutex), copied into every published snapshot.
static std::vector<SnapBrick> g_bus_bricks;

// ── Audio callback ────────────────────────────────────────────────────────────

// Master mix: advance the clock, render the clip snapshot into `out`.
// Shared by the playback-only callback and the duplex callback. No
// allocations; the only lock is the snapshot pointer swap (bounded).
static void mix_master(float* out, ma_uint32 frameCount) {
    size_t pos  = g_read_pos.load(std::memory_order_relaxed);
    size_t need = (size_t)frameCount * 2;
    const bool transport = g_transport.load(std::memory_order_relaxed);

    // Advance the timeline clock first — g_read_pos is our master clock, not a source cursor.
    // With a loop region set, the clock wraps end → start; one increment of
    // g_loop_cycles per wrap is the recorder's take boundary signal.
    const bool   loop_on = g_loop_on.load(std::memory_order_relaxed);
    const size_t lp_s    = g_loop_start.load(std::memory_order_relaxed);
    const size_t lp_e    = g_loop_end.load(std::memory_order_relaxed);
    if (transport) {
        size_t new_pos = pos + need;
        if (loop_on && lp_e > lp_s) {
            while (new_pos >= lp_e) {
                new_pos = lp_s + (new_pos - lp_e);
                g_loop_cycles.fetch_add(1, std::memory_order_relaxed);
            }
        }
        g_read_pos.store(new_pos, std::memory_order_relaxed);
    }

    // Start with silence.
    memset(out, 0, need * sizeof(float));

    // Inline fade helper.
    auto clip_fade = [](const ClipInfo& cl, float t) -> float {
        float fade = 1.f;
        float dt_in  = t - cl.tl_start;
        float dt_out = cl.tl_end - t;
        if (cl.fade_in  > 0.f && dt_in  < cl.fade_in)  fade = dt_in / cl.fade_in;
        if (cl.fade_out > 0.f && dt_out < cl.fade_out) fade = fminf(fade, dt_out / cl.fade_out);
        return fade;
    };

    // Grab the published snapshot — bounded wait (publisher holds the lock
    // for one pointer swap), never a skipped block. Clips mix only while the
    // transport plays; a monitor-only device run outputs just the mic.
    std::shared_ptr<const ClipSnapshot> snap;
    if (transport) {
        std::lock_guard<std::mutex> lk(g_snap_mutex);
        snap = g_snap;
    }

    for (ma_uint32 f = 0; snap && f < frameCount; ++f) {
        // Per-frame position with loop wrap so the block that crosses the
        // boundary mixes the loop start, not audio past the loop end.
        size_t fpos = pos + (size_t)f * 2;
        if (loop_on && lp_e > lp_s)
            while (fpos >= lp_e) fpos = lp_s + (fpos - lp_e);
        float t = (float)(fpos / 2) / 44100.f;

        // ── All clips (Video + Audio) read from per-source PCM buffers ──────────
        // Video and Audio clips use the same source-buffer system so they layer
        // cleanly within their brick range regardless of clip type.
        // Owning bus brick for a clip at time t: the brick on the highest track
        // ABOVE the clip (brick.track < clip.track) whose span [start,end)
        // contains t. -1 = ungrouped (sums straight to output). Brick i → slot
        // i+1; slot 0 is the direct/ungrouped bus.
        auto owner_brick = [&](int cl_track) -> int {
            int best = -1, best_track = -1;
            for (int i = 0; i < (int)snap->bricks.size(); ++i) {
                const SnapBrick& b = snap->bricks[i];
                if (b.track < cl_track && t >= b.start && t < b.end && b.track > best_track) {
                    best_track = b.track; best = i;
                }
            }
            return best;
        };

        auto mix_clip = [&](const ClipInfo& cl, float global_vol,
                            float (*acc)[2]) {
            int ob = owner_brick(cl.track);
            // PDC: clips routed through a brick with grain FX read ahead by its
            // chain latency so the post-chain audio lands back on the grid.
            float tb = t + (ob >= 0 ? snap->bricks[ob].lat_s : 0.f);
            if (tb < cl.tl_start || tb >= cl.tl_end) return;
            if (!cl.buf) return;
            // Source SAMPLE position in double, built directly from the integer
            // master frame — NOT float src_t*44100. When in_point*44100 lands on
            // or near an integer (in_point 0, or any take trimmed to a "round"
            // point like 7.8 s → 343980), the float product straddles sample
            // boundaries and (size_t)(src_t*44100) stalls then jumps every few
            // samples. That stutters plain playback, and the FX chain's frame_idx
            // (below) keeps failing its == last+1 test, machine-gunning the
            // jump-reset that wipes grain/autotune state into dropouts & silence.
            double lat   = (ob >= 0 ? (double)snap->bricks[ob].lat_s : 0.0);
            double frame = (double)(fpos / 2) + lat * 44100.0;
            double src_samp = (double)cl.in_point * 44100.0
                            + (frame - (double)cl.tl_start * 44100.0) * (double)cl.speed;
            if (src_samp < 0.0) return;
            size_t sp = (size_t)src_samp * 2;
            if (sp + 1 >= cl.buf->size) return;
            float sl = cl.buf->data[sp], sr2 = cl.buf->data[sp+1];
            float src_t = (float)(src_samp * (1.0 / 44100.0));   // seconds, for FX windows
            // Live FX, pre-fader — same FXUnits the export bake runs. frame_idx
            // is the integer master frame, so contiguous playback never trips the
            // jump-reset (mirrors the monitor path's g_mon_frame_ctr counter).
            if (cl.chain)
                audio_fx_chain_process_seg(cl.chain, sl, sr2, src_t,
                                           (int64_t)(fpos / 2));
            float fade = clip_fade(cl, tb);
            float vraw = cl.vol_keys.empty() ? cl.volume
                       : cl.vol_keys.eval(tb - cl.tl_start);
            float pan  = cl.pan_keys.empty() ? cl.pan
                       : fmaxf(-1.f, fminf(1.f, cl.pan_keys.eval(tb - cl.tl_start)));
            float vol  = fmaxf(0.f, vraw) * global_vol * fade;
            float panL = pan <= 0.f ? 1.f : (1.f - pan);
            float panR = pan >= 0.f ? 1.f : (1.f + pan);
            int slot = (ob >= 0 && ob + 1 < AB_MAX) ? ob + 1 : 0;
            acc[slot][0] += sl  * vol * panL;
            acc[slot][1] += sr2 * vol * panR;
        };

        float bus_acc[AB_MAX][2] = {};
        for (const auto& cl : snap->vid_clips) mix_clip(cl, g_volume, bus_acc);
        for (const auto& cl : snap->clips)     mix_clip(cl, 1.f, bus_acc);

        // Bus bricks → output: each brick runs its live chain on its submix,
        // then sums into the output with its gain. Ungrouped audio (slot 0)
        // passes straight through. Jump detection rides the master-clock frame
        // index, so seeks and loop wraps wipe tails.
        int64_t fidx = (int64_t)(fpos / 2);
        float mL = bus_acc[0][0], mR = bus_acc[0][1];
        for (int i = 0; i < (int)snap->bricks.size() && i + 1 < AB_MAX; ++i) {
            float L = bus_acc[i+1][0], R = bus_acc[i+1][1];
            if (snap->bricks[i].chain)
                audio_fx_chain_process_seg(snap->bricks[i].chain, L, R, t, fidx);
            mL += L * snap->bricks[i].gain;
            mR += R * snap->bricks[i].gain;
        }
        out[f*2]   += mL;
        out[f*2+1] += mR;
    }

    // Hard-clamp to prevent inter-clip summing from clipping.
    for (size_t i = 0; i < need; ++i)
        out[i] = fmaxf(-1.f, fminf(1.f, out[i]));
}

// Start-ramp: 0→1 over FADE_LEN frames after a device (re)start so the swap
// between the playback-only and duplex devices never clicks.
static void apply_fade_in(float* out, ma_uint32 frameCount) {
    int fp = g_fade_pos.load(std::memory_order_relaxed);
    if (fp >= FADE_LEN) return;
    for (ma_uint32 f = 0; f < frameCount; ++f) {
        float g = fp < FADE_LEN ? (float)fp / (float)FADE_LEN : 1.f;
        out[f*2]   *= g;
        out[f*2+1] *= g;
        ++fp;
    }
    g_fade_pos.store(fp, std::memory_order_relaxed);
}

// Normal mode: playback-only device, mix only.
// Master meter: fed the FINAL post-clamp/post-fade buffer of every output
// callback — exactly what reaches the device. Integrated resets on play.
static LoudnessMeter g_master_meter;
LoudnessSnapshot audio_master_meter() { return g_master_meter.snapshot(); }

static void data_callback(ma_device*, void* pOutput, const void*, ma_uint32 frameCount) {
    float* out = (float*)pOutput;
    if (g_perf_owns.load(std::memory_order_relaxed)) {
        memset(out, 0, (size_t)frameCount * 2 * sizeof(float));
        return;
    }
    mix_master(out, frameCount);
    apply_fade_in(out, frameCount);
    if (g_transport.load(std::memory_order_relaxed))
        g_master_meter.process(out, frameCount);
}

// Performance-mode input: gate the live mic, push the gated signal to the
// monitor ring and the raw (or baked) signal to the capture ring. Runs on
// the audio thread of whichever backend is active.
static void perf_input_block(const float* in, uint32_t frameCount) {
    AudioFXChain* fxc = g_mon_fx_on.load(std::memory_order_relaxed)
                      ? g_mon_chain.load(std::memory_order_acquire) : nullptr;
    const bool gate = g_gate_on.load(std::memory_order_relaxed);
    const bool bake = g_gate_bake.load(std::memory_order_relaxed);
    const bool mon  = g_monitor_on.load(std::memory_order_relaxed);
#ifdef HAVE_PIPEWIRE
    const bool vmic = g_vmic_on.load(std::memory_order_relaxed);
#else
    const bool vmic = false;
#endif
    // Virtual-mic block staging (stack, no allocation on the audio thread).
    float vm_buf[512 * 2];
    uint32_t vm_fill = 0;
    // Windowed monitoring: run the FX through the same windowed processor
    // playback/export use, gated on the LIVE playhead — so the monitor follows
    // each brick's span whether you're recording, playing, or just scrubbing.
    // src_t advances per sample while rolling and stays put while parked;
    // perf_input_block runs before perf_output_block advances g_read_pos, so
    // mon_base is the block-start master frame (also tracks manual seeks).
    const bool win_mon = g_mon_windowed.load(std::memory_order_relaxed);
    const bool rolling = g_transport.load(std::memory_order_relaxed);
    const float mon_bstart = g_mon_brick_start.load(std::memory_order_relaxed);
    const int64_t mon_base = (int64_t)(g_read_pos.load(std::memory_order_relaxed) / 2);
    const float inv_sr = 1.f / 44100.f;
    uint32_t cw = g_cap_w.load(std::memory_order_relaxed);
    const uint32_t cr = g_cap_r.load(std::memory_order_acquire);
    uint32_t mw = g_monr_w.load(std::memory_order_relaxed);
    const uint32_t mr = g_monr_r.load(std::memory_order_acquire);
    float in_pk = 0.f;
    for (uint32_t f = 0; f < frameCount; ++f) {
        float l = in[f*2], r2 = in[f*2+1];
        in_pk = fmaxf(in_pk, fmaxf(fabsf(l), fabsf(r2)));
        // Gate: leaky RMS² of the mono sum drives a smoothed 0→1 gain.
        float mono = 0.5f * (l + r2);
        g_gate_energy = 0.999f * g_gate_energy + 0.001f * mono * mono;
        float open  = g_gate_energy > GATE_THRESHOLD ? 1.f : 0.f;
        float coeff = open > g_gate_gain ? (1.f - GATE_ATTACK) : (1.f - GATE_RELEASE);
        g_gate_gain += coeff * (open - g_gate_gain);
        float gg = gate ? g_gate_gain : 1.f;
        if ((mon || vmic) && (mw - mr) < MONR_N - 2) {
            float ml = l * gg, mr2 = r2 * gg;
            if (fxc) {
                if (win_mon) {
                    float src_t = (float)(mon_base + (rolling ? (int64_t)f : 0))
                                  * inv_sr - mon_bstart;
                    audio_fx_chain_process_seg(fxc, ml, mr2, src_t, g_mon_frame_ctr);
                } else {
                    audio_fx_chain_process(fxc, ml, mr2);
                }
                ++g_mon_frame_ctr;
            }
            // Local monitor ring only when the user wants to hear themself —
            // the virtual mic works with local monitoring off (calls).
            if (mon) {
                g_monr[mw++ & MONR_MASK] = ml;
                g_monr[mw++ & MONR_MASK] = mr2;
            }
#ifdef HAVE_PIPEWIRE
            if (vmic) {
                vm_buf[vm_fill*2]   = ml;
                vm_buf[vm_fill*2+1] = mr2;
                if (++vm_fill == 512) {
                    audio_pw_vmic_push(vm_buf, vm_fill);
                    vm_fill = 0;
                }
            }
#endif
        }
        // Recorded stream: raw by default; gated only when bake is on.
        float cl = bake ? l * gg : l, cr2 = bake ? r2 * gg : r2;
        if (cw - cr < CAP_N - 2) {
            g_cap_ring[cw++ & CAP_MASK] = cl;
            g_cap_ring[cw++ & CAP_MASK] = cr2;
        }
    }
    g_cap_w.store(cw, std::memory_order_release);
    g_in_peak.store(in_pk, std::memory_order_relaxed);
    g_monr_w.store(mw, std::memory_order_release);
#ifdef HAVE_PIPEWIRE
    if (vm_fill) audio_pw_vmic_push(vm_buf, vm_fill);
#endif
}

// Performance-mode output: timeline mix + drain the monitor ring on top.
static void perf_output_block(float* out, uint32_t frameCount) {
    mix_master(out, frameCount);

    // Stall detection from callback wall-clock gaps (audio thread only).
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
        if (g_last_cb_time > 0.0 && now - g_last_cb_time > STALL_GAP_S)
            g_xruns.fetch_add(1, std::memory_order_relaxed);
        g_last_cb_time = now;
    }

    if (g_monitor_on.load(std::memory_order_relaxed)) {
        uint32_t w = g_monr_w.load(std::memory_order_acquire);
        uint32_t r = g_monr_r.load(std::memory_order_relaxed);
        // Backlog past ~90 ms (start hiccup, stall) → skip to ~12 ms so the
        // monitor stays tight instead of turning into an echo.
        if (w - r > 8192u) r = w - 1024u;
        const uint32_t need = frameCount * 2;
        for (uint32_t i = 0; i < need && r != w; ++i)
            out[i] += g_monr[r++ & MONR_MASK];
        g_monr_r.store(r, std::memory_order_release);
        for (uint32_t i = 0; i < need; ++i)
            out[i] = fmaxf(-1.f, fminf(1.f, out[i]));
    }
    apply_fade_in(out, frameCount);
    if (g_transport.load(std::memory_order_relaxed))
        g_master_meter.process(out, frameCount);
}

// miniaudio duplex backend (fallback when PipeWire isn't available): input
// is pushed and drained within the SAME callback, so the monitor ring adds
// zero latency here.
static void duplex_callback(ma_device*, void* pOutput, const void* pInput, ma_uint32 frameCount) {
    if (pInput) perf_input_block((const float*)pInput, frameCount);
    perf_output_block((float*)pOutput, frameCount);
}

// ── Output device ─────────────────────────────────────────────────────────────
// Opening, starting, stopping and closing a device take long when the sound
// server is missing, and may never return when it is stuck. One thread does all
// of it and owns the device; everyone else says what they want and carries on.

namespace {
struct Output {
    std::mutex              m;
    std::condition_variable changed;
    uint64_t asks  = 0;       // raised to open the device, or to look for one again
    bool     run   = false;
    bool     quit  = false;
    bool     alive = false;   // the thread exists
};
}
// Never freed: the thread may outlive static destruction.
static Output& g_out = *new Output;
static ma_device           g_device;               // output thread only
static std::atomic<bool>   g_out_running{false};
static std::atomic<float>  g_out_latency{0.f};
static std::atomic<double> g_out_asked{0.0};       // when playback last asked for sound
static std::atomic<bool>   g_out_stalled{false};   // claims to run but takes no samples

static void device_notification(const ma_device_notification* n) {
    if (n->type == ma_device_notification_type_started) g_out_running.store(true);
    if (n->type == ma_device_notification_type_stopped) g_out_running.store(false);
}

static bool open_device() {
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format      = ma_format_f32;
    cfg.playback.channels    = 2;
    cfg.sampleRate           = 44100;
    cfg.dataCallback         = data_callback;
    cfg.notificationCallback = device_notification;
    if (ma_device_init(nullptr, &cfg, &g_device) != MA_SUCCESS) return false;
    fprintf(stderr, "[audio] output: %s, %s\n", ma_get_backend_name(g_device.pContext->backend), g_device.playback.name);
    const ma_uint32 rate = g_device.playback.internalSampleRate;
    g_out_latency.store(rate ? (float)g_device.playback.internalPeriodSizeInFrames / (float)rate : 0.f);
    return true;
}

// Opened while the sound server was away, the device is a bare or a pretend
// one: worth another look now that the server is back.
static bool better_output() {
    const ma_backend now = g_device.pContext->backend;
    if (now == ma_backend_null) return true;
    const char* dir = getenv("XDG_RUNTIME_DIR");
    return now == ma_backend_alsa && dir && access((std::string(dir) + "/pulse/native").c_str(), F_OK) == 0;
}

static void output_main() {
    uint64_t seen = 0;
    bool open = false, running = false;
    auto close_device = [&] {
        ma_device_stop(&g_device);
        ma_device_uninit(&g_device);
        g_out_running.store(false);
        open = running = false;
    };
    for (;;) {
        bool run, asked;
        {
            std::unique_lock<std::mutex> lk(g_out.m);
            g_out.changed.wait(lk, [&] { return g_out.quit || g_out.asks != seen || (open && g_out.run != running); });
            if (g_out.quit) break;
            asked = g_out.asks != seen;
            seen  = g_out.asks;
            run   = g_out.run;
        }
        // Playing again after the device went away: look for one that works.
        if (asked && open && run &&
            ((running && !ma_device_is_started(&g_device)) || g_out_stalled.load() || (!running && better_output())))
            close_device();
        if (asked) g_out_stalled.store(false);
        if (asked && !open) open = open_device();
        if (!open || run == running) continue;
        if (run) {
            g_fade_pos.store(0, std::memory_order_relaxed);
            if (ma_device_start(&g_device) == MA_SUCCESS) running = true;
            else close_device();
        } else {
            ma_device_stop(&g_device);
            running = false;
        }
    }
    if (open) close_device();
    std::lock_guard<std::mutex> lk(g_out.m);
    g_out.alive = false;
    g_out.changed.notify_all();
}

static void output_want(bool run, bool ask) {
    std::lock_guard<std::mutex> lk(g_out.m);
    if (g_out.quit) return;
    if (!g_out.alive && ask) {
        g_out.alive = true;
        std::thread(output_main).detach();
    }
    g_out.run = run;
    if (ask) ++g_out.asks;
    g_out.changed.notify_all();
}

void audio_init() {
    std::lock_guard<std::mutex> lk(g_out.m);
    if (g_out.alive) return;
    g_out.alive = true;
    ++g_out.asks;
    std::thread(output_main).detach();
}

void audio_reset() {
    g_transport.store(false, std::memory_order_relaxed);  // so capture_stop won't restart playback
    output_want(false, false);
    audio_capture_stop();
    audio_clear_loop();
    g_read_pos.store(0, std::memory_order_relaxed);
}

void audio_shutdown() {
    audio_reset();
    // A stuck sound server must not keep the app from closing.
    std::unique_lock<std::mutex> lk(g_out.m);
    g_out.quit = true;
    g_out.changed.notify_all();
    if (g_out.changed.wait_for(lk, std::chrono::milliseconds(500), [] { return !g_out.alive; }))
        g_out.quit = false;   // audio_init() may start over
}

AudioClock audio_clock() {
    const double now = mono_now();
    if (now - g_out_asked.load() < 0.5)
        return g_cap_init || g_out_running.load() ? AudioClock::Running : AudioClock::Starting;
    // A sound server that dies can leave the device "running" without ever
    // asking for samples again.
    static size_t s_pos = 0;
    static double s_moved = 0.0, s_seen = 0.0;
    const size_t pos = g_read_pos.load(std::memory_order_relaxed);
    if (pos != s_pos) g_out_stalled.store(false);
    if (pos != s_pos || now - s_seen > 0.25) s_moved = now;   // moving, or nobody was looking
    s_pos  = pos;
    s_seen = now;
    if (now - s_moved > 0.5) g_out_stalled.store(true);
    if (g_out_stalled.load()) return AudioClock::None;
    return g_cap_init || g_out_running.load() ? AudioClock::Running : AudioClock::None;
}

void audio_play() {
    // Fresh integrated-LUFS measurement per listen-through.
    g_master_meter.reset(44100.f);
    g_transport.store(true, std::memory_order_relaxed);
    if (g_cap_init) {
        // Perf mode: the duplex device owns the output and is already running.
        if (g_duplex_init && !ma_device_is_started(&g_duplex)) {
            g_fade_pos.store(0, std::memory_order_relaxed);
            ma_device_start(&g_duplex);
        }
        return;
    }
    g_out_asked.store(mono_now());
    output_want(true, true);
}

void audio_pause() {
    g_transport.store(false, std::memory_order_relaxed);
    // Perf mode keeps the duplex device alive — the mic stays audible while
    // the timeline is paused (mix_master idles on !transport).
    if (g_cap_init) return;
    output_want(false, false);
}
void audio_set_volume(float v) { g_volume = (v < 0.f) ? 0.f : (v > 4.f) ? 4.f : v; }

void audio_seek(float seconds) {
    if (seconds < 0.f) seconds = 0.f;
    // The end of the timeline is enforced upstream (last_playable_time and the
    // end-of-project stop), not here.
    g_read_pos.store((size_t)(seconds * 44100.f) * 2, std::memory_order_relaxed);
}

float audio_position() {
    return (float)(g_read_pos.load(std::memory_order_relaxed) / 2) / 44100.f;
}

float audio_latency() {
#ifdef HAVE_PIPEWIRE
    if (g_cap_init && g_perf_pw) return audio_pw_period_s();
#endif
    // Whichever device currently owns the output.
    if (!g_cap_init || !g_duplex_init) return g_out_latency.load();
    ma_uint32 period = g_duplex.playback.internalPeriodSizeInFrames;
    ma_uint32 rate   = g_duplex.playback.internalSampleRate;
    if (rate == 0) return 0.f;
    return (float)period / (float)rate;
}

// ── Loop region ───────────────────────────────────────────────────────────────

void audio_set_loop(float start_sec, float end_sec) {
    if (end_sec <= start_sec) { audio_clear_loop(); return; }
    g_loop_start.store((size_t)(start_sec * 44100.f) * 2, std::memory_order_relaxed);
    g_loop_end.store((size_t)(end_sec * 44100.f) * 2, std::memory_order_relaxed);
    g_loop_on.store(true, std::memory_order_relaxed);
}

void audio_clear_loop() {
    g_loop_on.store(false, std::memory_order_relaxed);
}

bool     audio_loop_active() { return g_loop_on.load(std::memory_order_relaxed); }
uint64_t audio_loop_cycles() { return g_loop_cycles.load(std::memory_order_relaxed); }

// ── Mic capture (performance mode) ────────────────────────────────────────────
// audio_capture_start/stop = enter/leave performance mode: the playback-only
// device stops and the duplex device takes over the output (and the master
// clock with it — g_read_pos is shared, so the handoff is seamless).

// Device picker: enumeration context + current selection (-1 = default).
static ma_context g_ma_ctx;
static bool       g_ma_ctx_init = false;
static std::vector<std::string>  g_cap_dev_names;
static std::vector<ma_device_id> g_cap_dev_ids;
static int        g_cap_sel = -1;

static bool ensure_ma_ctx() {
    if (g_ma_ctx_init) return true;
    if (ma_context_init(nullptr, 0, nullptr, &g_ma_ctx) != MA_SUCCESS) return false;
    g_ma_ctx_init = true;
    return true;
}

std::vector<std::string> audio_capture_devices() {
    g_cap_dev_names.clear();
    g_cap_dev_ids.clear();
    if (!ensure_ma_ctx()) return g_cap_dev_names;
    ma_device_info* play = nullptr; ma_uint32 nplay = 0;
    ma_device_info* cap  = nullptr; ma_uint32 ncap  = 0;
    if (ma_context_get_devices(&g_ma_ctx, &play, &nplay, &cap, &ncap) != MA_SUCCESS)
        return g_cap_dev_names;
    for (ma_uint32 i = 0; i < ncap; ++i) {
        g_cap_dev_names.push_back(cap[i].name);
        g_cap_dev_ids.push_back(cap[i].id);
    }
    if (g_cap_sel >= (int)g_cap_dev_ids.size()) g_cap_sel = -1;
    return g_cap_dev_names;
}

void audio_capture_select(int index) {
    g_cap_sel = (index >= 0 && index < (int)g_cap_dev_ids.size()) ? index : -1;
}

int audio_capture_selected() { return g_cap_sel; }

std::string audio_capture_pulse_source(int index) {
    if (index < 0 || index >= (int)g_cap_dev_ids.size()) return std::string();
    return std::string(g_cap_dev_ids[(size_t)index].pulse);  // pulse name == pw node name
}

bool audio_vmic_set(bool on) {
#ifdef HAVE_PIPEWIRE
    if (on) {
        if (!audio_pw_vmic_start()) return false;
        g_vmic_on.store(true, std::memory_order_relaxed);
        audio_capture_start();          // mic must flow for the source to speak
        return true;
    }
    g_vmic_on.store(false, std::memory_order_relaxed);
    audio_pw_vmic_stop();
    // Capture keep-alive is the recorder's decision (it also considers
    // monitoring/recording); it stops the device on its next tick if idle.
    return true;
#else
    (void)on;
    return false;                        // no PipeWire on this system
#endif
}
bool audio_vmic_get() { return g_vmic_on.load(std::memory_order_relaxed); }

void audio_monitor_set(bool on) {
    // Monitoring needs the duplex device — enter performance mode if the
    // caller hasn't already (panel does, IPC paths may not).
    if (on && !g_cap_init && !audio_capture_start()) return;
    g_monitor_on.store(on, std::memory_order_relaxed);
}

bool audio_monitor_get() { return g_monitor_on.load(std::memory_order_relaxed); }

bool audio_capture_start() {
    if (g_cap_init) return true;

    // Fresh state for this perf-mode run (shared by both backends).
    g_cap_r.store(g_cap_w.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_monr_r.store(g_monr_w.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_gate_energy  = 1e-6f;
    g_gate_gain    = 0.f;
    g_xruns.store(0, std::memory_order_relaxed);
    g_last_cb_time = 0.0;
    g_fade_pos.store(0, std::memory_order_relaxed);
    g_perf_owns.store(true);

#ifdef HAVE_PIPEWIRE
    // Native PipeWire stream pair first — it gets the real 128-frame quantum
    // the pulse shim refuses (~6 ms round trip vs ~14 ms).
    {
        const char* target = nullptr;
        if (g_cap_sel >= 0 && g_cap_sel < (int)g_cap_dev_ids.size())
            target = g_cap_dev_ids[(size_t)g_cap_sel].pulse;  // pulse name == pw node name
        if (audio_pw_start(perf_input_block, perf_output_block, target)) {
            output_want(false, false);
            g_perf_pw  = true;
            g_cap_init = true;
            return true;
        }
    }
#endif

    ma_device_config cfg = ma_device_config_init(ma_device_type_duplex);
    cfg.capture.format    = ma_format_f32;
    cfg.capture.channels  = 2;   // miniaudio upmixes mono mics for us
    cfg.playback.format   = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate        = 44100;
    cfg.dataCallback      = duplex_callback;
    cfg.periodSizeInFrames = 128;   // ~2.9 ms — the whole point of perf mode
    if (g_cap_sel >= 0 && g_cap_sel < (int)g_cap_dev_ids.size())
        cfg.capture.pDeviceID = &g_cap_dev_ids[g_cap_sel];
    ma_context* ctx = (cfg.capture.pDeviceID && ensure_ma_ctx()) ? &g_ma_ctx : nullptr;

    if (ma_device_init(ctx, &cfg, &g_duplex) != MA_SUCCESS) {
        // Some routes refuse small periods — retry at the backend default
        // before giving up (still beats the old two-device path).
        cfg.periodSizeInFrames = 0;
        if (ma_device_init(ctx, &cfg, &g_duplex) != MA_SUCCESS) { g_perf_owns.store(false); return false; }
    }
    g_duplex_init = true;

    if (ma_device_start(&g_duplex) != MA_SUCCESS) {
        ma_device_uninit(&g_duplex);
        g_duplex_init = false;
        g_perf_owns.store(false);
        return false;
    }
    // Output handoff: the duplex device owns the mix now. g_read_pos is
    // shared, so playback continues from the same master-clock position.
    output_want(false, false);
    g_cap_init = true;
    return true;
}

void audio_capture_stop() {
    if (!g_cap_init) return;
    g_monitor_on.store(false, std::memory_order_relaxed);
#ifdef HAVE_PIPEWIRE
    if (g_perf_pw) {
        audio_pw_stop();
        g_perf_pw = false;
    } else
#endif
    {
        ma_device_stop(&g_duplex);
        ma_device_uninit(&g_duplex);
        g_duplex_init = false;
    }
    g_cap_init = false;
    g_perf_owns.store(false);
    // Hand the output back to the normal device if the transport is rolling.
    if (g_transport.load(std::memory_order_relaxed)) {
        g_out_asked.store(mono_now());
        output_want(true, true);
    }
}

bool audio_capture_active() { return g_cap_init; }
float audio_input_peak() {
    return g_cap_init ? g_in_peak.load(std::memory_order_relaxed) : 0.f;
}

// External-capture injection: copy + (if needed) linear-resample the block
// into the injected SPSC ring. Runs on the pushing capture thread — never the
// render callback — so resampling here is fine. No allocation, no locks.
// Overflow = reject newest: frames that don't fit are dropped and counted.
void audio_capture_push(const float* in, size_t frames, double sample_rate) {
    if (!in || frames == 0 || !(sample_rate > 0.0)) return;

    uint32_t       w = g_inj_w.load(std::memory_order_relaxed);
    const uint32_t r = g_inj_r.load(std::memory_order_acquire);
    uint64_t accepted = 0, dropped = 0;
    auto emit = [&](float l, float rr) {
        if ((uint32_t)(w - r) < INJ_N - 2) {
            g_inj_ring[w++ & INJ_MASK] = l;
            g_inj_ring[w++ & INJ_MASK] = rr;
            ++accepted;
        } else {
            ++dropped;  // reject newest — never overwrite undrained audio
        }
    };

    if (sample_rate == 44100.0) {
        for (size_t f = 0; f < frames; ++f) emit(in[f*2], in[f*2+1]);
        g_inj_has_prev = false;  // rate matches: no resampler carry
        g_inj_phase    = 0.0;
        g_inj_rate     = sample_rate;
    } else {
        if (sample_rate != g_inj_rate) {  // stream (re)start or rate change
            g_inj_has_prev = false;
            g_inj_phase    = 0.0;
            g_inj_rate     = sample_rate;
        }
        // Virtual source stream = [prev frame?] + this block; fractional
        // position p advances by src/dst rate per output sample and carries
        // across pushes so block boundaries stay continuous.
        const double step = sample_rate / 44100.0;
        const size_t off  = g_inj_has_prev ? 1 : 0;
        const size_t M    = frames + off;                 // source frames avail
        auto s_l = [&](size_t i) { return (off && i == 0) ? g_inj_prev_l : in[(i - off) * 2]; };
        auto s_r = [&](size_t i) { return (off && i == 0) ? g_inj_prev_r : in[(i - off) * 2 + 1]; };
        const double last = (double)(M - 1);
        double p = g_inj_phase;
        while (p <= last) {
            const size_t i    = (size_t)p;
            const double frac = p - (double)i;
            float l, rr;
            if (i + 1 < M) {
                l  = (float)(s_l(i) + frac * (s_l(i + 1) - s_l(i)));
                rr = (float)(s_r(i) + frac * (s_r(i + 1) - s_r(i)));
            } else {  // p == last exactly: frac 0, no right neighbor needed
                l = s_l(i); rr = s_r(i);
            }
            emit(l, rr);
            p += step;
        }
        g_inj_phase    = p - last;  // ∈ (0, step] past the last source frame
        g_inj_prev_l   = in[(frames - 1) * 2];
        g_inj_prev_r   = in[(frames - 1) * 2 + 1];
        g_inj_has_prev = true;
    }

    g_inj_w.store(w, std::memory_order_release);
    if (accepted) g_inj_frames.fetch_add(accepted, std::memory_order_relaxed);
    if (dropped)  g_inj_dropped.fetch_add(dropped, std::memory_order_relaxed);
}

uint64_t audio_capture_injected_frames() { return g_inj_frames.load(std::memory_order_relaxed); }
uint64_t audio_capture_dropped_frames()  { return g_inj_dropped.load(std::memory_order_relaxed); }

void audio_capture_drain(std::vector<float>& out) {
    // Native device capture (duplex callback producer).
    {
        const uint32_t w = g_cap_w.load(std::memory_order_acquire);
        uint32_t       r = g_cap_r.load(std::memory_order_relaxed);
        if (r != w) {
            out.reserve(out.size() + (size_t)(w - r));
            while (r != w) out.push_back(g_cap_ring[r++ & CAP_MASK]);
            g_cap_r.store(r, std::memory_order_release);
        }
    }
    // Injected capture (audio_capture_push producer) drains through the same
    // contract. In practice only one source is live at a time (iOS injects,
    // desktop uses the device), so appending both is unambiguous.
    {
        const uint32_t w = g_inj_w.load(std::memory_order_acquire);
        uint32_t       r = g_inj_r.load(std::memory_order_relaxed);
        if (r != w) {
            out.reserve(out.size() + (size_t)(w - r));
            while (r != w) out.push_back(g_inj_ring[r++ & INJ_MASK]);
            g_inj_r.store(r, std::memory_order_release);
        }
    }
}

float audio_capture_latency() {
    if (!g_cap_init) return 0.f;
#ifdef HAVE_PIPEWIRE
    if (g_perf_pw) return audio_pw_period_s();
#endif
    if (!g_duplex_init) return 0.f;
    ma_uint32 period = g_duplex.capture.internalPeriodSizeInFrames;
    ma_uint32 rate   = g_duplex.capture.internalSampleRate;
    if (rate == 0) return 0.f;
    return (float)period / (float)rate;
}

bool     audio_perf_mode()  { return g_cap_init; }
uint32_t audio_perf_xruns() { return g_xruns.load(std::memory_order_relaxed); }
void audio_gate_set(bool on)       { g_gate_on.store(on, std::memory_order_relaxed); }
bool audio_gate_get()              { return g_gate_on.load(std::memory_order_relaxed); }
void audio_gate_bake_set(bool on)  { g_gate_bake.store(on, std::memory_order_relaxed); }
bool audio_gate_bake_get()         { return g_gate_bake.load(std::memory_order_relaxed); }

void audio_monitor_fx_set(bool on) { g_mon_fx_on.store(on, std::memory_order_relaxed); }
bool audio_monitor_fx_get()        { return g_mon_fx_on.load(std::memory_order_relaxed); }

void audio_monitor_chain_set(const std::vector<AudioFX>& stages) {
    AudioFXChain* next = stages.empty()
                       ? nullptr : audio_fx_chain_create(stages, 44100.f);
    g_mon_windowed.store(false, std::memory_order_release);   // plain (dial-in)
    AudioFXChain* old = g_mon_chain.exchange(next, std::memory_order_acq_rel);
    if (old) {
        // Grace period: any in-flight audio block is ≤ a few ms; 20 ms is
        // generous. UI-thread sleep, imperceptible at chain-change cadence.
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, nullptr);
        audio_fx_chain_free(old);
    }
}

void audio_monitor_chain_set_seg(const std::vector<AudioFXSegment>& segs,
                                 float brick_start) {
    AudioFXChain* next = segs.empty()
                       ? nullptr : audio_fx_chain_create_seg(segs, 44100.f);
    g_mon_brick_start.store(brick_start, std::memory_order_release);
    // windowed only when there's actually a chain; clears fall back to plain.
    g_mon_windowed.store(next != nullptr, std::memory_order_release);
    AudioFXChain* old = g_mon_chain.exchange(next, std::memory_order_acq_rel);
    if (old) {
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, nullptr);
        audio_fx_chain_free(old);
    }
}

bool audio_monitor_chain_active() {
    return g_mon_chain.load(std::memory_order_relaxed) != nullptr;
}

bool audio_probe(const std::string& path, AudioMeta& meta) {
#if !PMS_HAS_FFMPEG
    (void)path; (void)meta; return false;   // AVFoundation probe = Phase 4
#else
    AVFormatContext* fmt_ctx = nullptr;
    if (avformat_open_input(&fmt_ctx, path.c_str(), nullptr, nullptr) < 0) return false;
    if (avformat_find_stream_info(fmt_ctx, nullptr) < 0) {
        avformat_close_input(&fmt_ctx); return false;
    }
    meta.duration_secs = (fmt_ctx->duration != AV_NOPTS_VALUE && fmt_ctx->duration > 0)
                         ? (float)fmt_ctx->duration / (float)AV_TIME_BASE : 0.f;
    for (unsigned i = 0; i < fmt_ctx->nb_streams; ++i) {
        if (fmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            meta.sample_rate = fmt_ctx->streams[i]->codecpar->sample_rate;
#if LIBAVUTIL_VERSION_MAJOR >= 57
            meta.channels    = fmt_ctx->streams[i]->codecpar->ch_layout.nb_channels;
#else
            meta.channels    = fmt_ctx->streams[i]->codecpar->channels;
#endif
            break;
        }
    }
    avformat_close_input(&fmt_ctx);
    return true;
#endif
}

// ── Clip-based audio ──────────────────────────────────────────────────────────

bool audio_loading() { return g_decoding.load() > 0; }

// Decodes the audio of `path` into a file without a name in the media cache and
// maps it: the kernel holds the parts being played and drops the rest, where an
// hour of audio is 1.3 GB. Not in /tmp, which is often memory itself.
static std::shared_ptr<const AudioPcm> decode_source(const std::string& path, const std::atomic<bool>& cancel) {
    std::string name = media_cache_dir() + "/pcm-XXXXXX";
    const int fd = mkostemp(name.data(), O_CLOEXEC);
    if (fd < 0) { perror("[audio] cache file"); return nullptr; }
    unlink(name.c_str());

    const char* args[] = {
        "ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-i", path.c_str(),
        "-vn", "-ar", "44100", "-ac", "2", "-f", "f32le", "pipe:1", nullptr
    };
    const pid_t pid = fork();
    if (pid == 0) {
        const int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) dup2(dn, STDERR_FILENO);
        dup2(fd, STDOUT_FILENO);
        execvp("ffmpeg", const_cast<char**>(args));
        _exit(127);
    }
    int st = -1;
    if (pid > 0)
        while (waitpid(pid, &st, WNOHANG) == 0) {
            if (cancel.load() || g_shutdown.load()) kill(pid, SIGKILL);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    struct stat info{};
    std::shared_ptr<AudioPcm> pcm;
    if (pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 && fstat(fd, &info) == 0 && info.st_size >= (off_t)(2 * sizeof(float))) {
        void* map = mmap(nullptr, (size_t)info.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED) {
            pcm = std::make_shared<AudioPcm>();
            pcm->data = static_cast<const float*>(map);
            pcm->size = (size_t)info.st_size / sizeof(float);
        }
    }
    close(fd);
    return pcm;
}

std::shared_ptr<const AudioPcm> audio_decode(const std::string& path) { return decode_source(path, false); }

void audio_source_ensure(const std::string& path) {
    if (path.empty()) return;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lk(g_clip_mutex);
        for (auto& b : g_src_bufs)
            if (b.path == path) return;
        g_src_bufs.push_back({path, {}, cancel});
    }
    g_decoding.fetch_add(1);
    std::thread([path, cancel]() {
        auto pcm = decode_source(path, *cancel);
        {
            std::lock_guard<std::mutex> lk(g_clip_mutex);
            for (auto& b : g_src_bufs)
                if (b.cancel == cancel) { b.samples = std::move(pcm); break; }
        }
        g_decoding.fetch_sub(1);
    }).detach();
}

// Asks the kernel for what is about to play, so that the audio callback does
// not wait for the disk after a long pause or a seek.
static void read_ahead(const ClipInfo& c) {
    const double t = (double)(g_read_pos.load(std::memory_order_relaxed) / 2) / 44100.0;
    if (!c.buf || t < c.tl_start - 2.0 || t >= c.tl_end) return;
    static const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    const double src  = std::max(0.0, c.in_point + (t - c.tl_start) * c.speed);
    const size_t size = c.buf->size * sizeof(float);
    const size_t from = (size_t)(src * 44100.0) * 2 * sizeof(float) / page * page;
    if (from >= size) return;
    const size_t two_seconds = (size_t)(2.0 * 44100.0 * std::max(1.f, c.speed)) * 2 * sizeof(float);
    madvise((char*)c.buf->data + from, std::min(two_seconds, size - from), MADV_WILLNEED);
}

// Build ClipInfos for one snapshot half. Caller holds g_clip_mutex (for
// g_src_bufs and the chain registry). `half` namespaces the chain key so a
// video's embedded audio never shares DSP state with an audio clip that
// happens to have the same path+start.
static void clips_fill(std::vector<ClipInfo>& out, const std::vector<AudioClipDesc>& descs,
                       char half) {
    out.clear();
    for (const auto& d : descs) {
        ClipInfo ci;
        ci.track = d.track;
        ci.tl_start = d.tl_start; ci.tl_end  = d.tl_end;
        ci.in_point = d.in_point; ci.speed    = d.speed;
        ci.volume   = d.volume;   ci.pan      = d.pan;
        ci.fade_in  = d.fade_in;  ci.fade_out = d.fade_out;
        ci.vol_keys = d.vol_keys; ci.pan_keys = d.pan_keys;
        for (auto& b : g_src_bufs) {
            if (b.path == d.path) { ci.buf = b.samples; break; }
        }
        read_ahead(ci);

        // Live FX (DAW-style): one stateful chain per clip, rebuilt when the
        // effective segment set changes. Voice convert stays on its offline
        // path (vc_out_path source substitution).
        if (d.fx_hash != 0 && !d.fx_segs.empty() && ci.buf) {
            char keybuf[32];
            snprintf(keybuf, sizeof(keybuf), "%c%lld:", half,
                     (long long)llroundf(d.tl_start * 1000.f));
            std::string key = std::string(keybuf) + d.path;
            ChainSlot& slot = g_chain_reg[key];
            if (slot.hash != d.fx_hash || !slot.chain) {
                if (slot.chain) g_chain_retire.push_back({slot.chain, mono_now()});
                slot.chain = audio_fx_chain_create_seg(d.fx_segs, 44100.f);
                slot.hash  = d.fx_hash;
            }
            slot.last_use = mono_now();
            ci.chain = slot.chain;
        }

        out.push_back(ci);
    }
    chains_gc();
}

// Publish one half of the snapshot, carrying the other half over.
static void snapshot_publish(std::vector<ClipInfo>&& filled, bool video_half) {
    auto ns = std::make_shared<ClipSnapshot>();
    ns->bricks = g_bus_bricks;
    std::lock_guard<std::mutex> lk(g_snap_mutex);
    if (video_half) {
        ns->vid_clips = std::move(filled);
        ns->clips     = g_snap->clips;
    } else {
        ns->clips     = std::move(filled);
        ns->vid_clips = g_snap->vid_clips;
    }
    g_snap = std::move(ns);
}

void audio_bus_bricks_update(const std::vector<AudioBusBrick>& bricks) {
    std::lock_guard<std::mutex> lk(g_clip_mutex);
    std::vector<SnapBrick> out;
    out.reserve(bricks.size());
    for (int i = 0; i < (int)bricks.size() && i + 1 < AB_MAX; ++i) {
        const AudioBusBrick& d = bricks[(size_t)i];
        // Chain keyed by the brick's track+span so its DSP state survives the
        // per-frame republish (registry GC retires it when the brick is gone).
        char key[32];
        snprintf(key, sizeof(key), "BUS%d:%d", d.track,
                 (int)llroundf(d.start * 1000.f));
        ChainSlot& slot = g_chain_reg[key];
        uint64_t want = !d.stages.empty() ? (d.hash | 1ull) : 0ull;
        if (slot.hash != want) {
            if (slot.chain) g_chain_retire.push_back({slot.chain, mono_now()});
            slot.chain = want ? audio_fx_chain_create(d.stages, 44100.f) : nullptr;
            slot.hash  = want;
        }
        slot.last_use = mono_now();
        SnapBrick sb;
        sb.track = d.track; sb.start = d.start; sb.end = d.end;
        sb.gain  = d.gain;  sb.chain = slot.chain;
        sb.lat_s = slot.chain
            ? (float)audio_fx_chain_latency_frames(slot.chain) / 44100.f : 0.f;
        out.push_back(sb);
    }
    g_bus_bricks = std::move(out);
}

void audio_clips_update(const std::vector<AudioClipDesc>& descs) {
    std::vector<ClipInfo> filled;
    {
        std::lock_guard<std::mutex> lk(g_clip_mutex);
        clips_fill(filled, descs, 'A');
    }
    snapshot_publish(std::move(filled), false);
}

void video_audio_clips_update(const std::vector<AudioClipDesc>& descs) {
    std::vector<ClipInfo> filled;
    {
        std::lock_guard<std::mutex> lk(g_clip_mutex);
        clips_fill(filled, descs, 'V');
    }
    snapshot_publish(std::move(filled), true);
}

std::shared_ptr<const AudioPcm> audio_source_pcm(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_clip_mutex);
    for (auto& b : g_src_bufs)
        if (b.path == path) return b.samples;
    return nullptr;
}

void audio_clips_clear() {
    {
        std::lock_guard<std::mutex> lk(g_clip_mutex);
        for (auto& b : g_src_bufs) b.cancel->store(true);
        g_src_bufs.clear();
        // Snapshot is replaced below, so the audio thread can't be handed a
        // dying chain after this point; the grace list covers in-flight blocks.
        for (auto& [k, slot] : g_chain_reg)
            if (slot.chain) g_chain_retire.push_back({slot.chain, mono_now()});
        g_chain_reg.clear();
    }
    std::lock_guard<std::mutex> lk(g_snap_mutex);
    g_snap = std::make_shared<ClipSnapshot>();
}
