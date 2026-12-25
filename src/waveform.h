#pragma once
// Audio overview for drawing: minimum, maximum and RMS per bucket, at several
// resolutions. Decoded on a worker, kept on disk between runs, and readable
// while the decode is still running.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

// Values are square-root companded so quiet passages keep their detail in a
// byte: expand with wave_expand().
struct WavePeak { int8_t lo = 0, hi = 0; uint8_t rms = 0; };

inline float wave_expand(int8_t v)  { float a = (float)v / 127.f; return a < 0.f ? -a * a : a * a; }
inline float wave_expand(uint8_t v) { float a = (float)v / 255.f; return a * a; }

struct WaveformData {
    static constexpr int   LEVELS = 8;           // each level holds 4 buckets of the one before
    static constexpr int   CHUNK  = 1 << 16;
    static constexpr int   CHUNKS = 1024;        // 12 hours at level 0
    static constexpr float RATE   = 1500.f;      // level 0 buckets per second

    std::atomic<uint32_t> count[LEVELS] = {};    // buckets that may be read
    std::atomic<float>    peak{0.f};             // largest absolute sample so far
    std::atomic<bool>     done{false};

    const WavePeak& at(int level, uint32_t i) const { return chunks[level][i / CHUNK][i % CHUNK]; }
    float level_rate(int level) const { return RATE / (float)(1u << (2 * level)); }

    std::unique_ptr<WavePeak[]> chunks[LEVELS][CHUNKS];
};

// The overview for `path`, starting the decode on first use. Never null; it
// fills in as the worker goes and stays empty for files without sound. The
// pointer stays valid for the rest of the run.
const WaveformData* waveform_get(const std::string& path);
bool waveform_busy();
