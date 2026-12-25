#include "platform.h"
#include "waveform.h"

#if PMS_HAS_FFMPEG
#include "paths.h"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace {

struct Job { std::string path; WaveformData* data; };

std::unordered_map<std::string, std::unique_ptr<WaveformData>> s_waves;   // UI thread
std::mutex s_mu;
std::condition_variable s_cv;
std::deque<Job> s_jobs;
std::atomic<int> s_pending{0};
int s_workers = 0;

int8_t  squash(float v)  { float a = sqrtf(std::min(fabsf(v), 1.f)) * 127.f; return (int8_t)lrintf(v < 0.f ? -a : a); }
uint8_t squash_rms(float v) { return (uint8_t)lrintf(sqrtf(std::min(v, 1.f)) * 255.f); }

// Appends level 0 buckets and keeps the coarser levels complete up to the last
// whole group, publishing each only after its buckets are written.
struct Builder {
    WaveformData& w;
    uint32_t n[WaveformData::LEVELS] = {};
    float peak = 0.f;

    bool put(int level, const WavePeak& p) {
        uint32_t c = n[level] / WaveformData::CHUNK;
        if (c >= WaveformData::CHUNKS) return false;
        auto& chunk = w.chunks[level][c];
        if (!chunk) chunk = std::make_unique<WavePeak[]>(WaveformData::CHUNK);
        chunk[n[level] % WaveformData::CHUNK] = p;
        ++n[level];
        if (level + 1 < WaveformData::LEVELS && n[level] % 4 == 0) {
            WavePeak m = p;
            float sum = 0.f;
            for (uint32_t i = n[level] - 4; i < n[level]; ++i) {
                const WavePeak& q = w.at(level, i);
                m.lo = std::min(m.lo, q.lo);
                m.hi = std::max(m.hi, q.hi);
                float r = wave_expand(q.rms);
                sum += r * r;
            }
            m.rms = squash_rms(sqrtf(sum * 0.25f));
            put(level + 1, m);
        }
        return true;
    }
    void publish() {
        w.peak.store(peak, std::memory_order_relaxed);
        for (int l = 0; l < WaveformData::LEVELS; ++l) w.count[l].store(n[l], std::memory_order_release);
    }
};

// ── Disk copy ────────────────────────────────────────────────────────────────

struct Header {
    uint32_t magic = 0x31564157u;   // "WAV1"
    uint32_t count = 0;
    int64_t  mtime = 0, size = 0;
    float    peak = 0.f;
};

bool stamp(const std::string& path, Header& h) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return false;
    h.mtime = (int64_t)st.st_mtime;
    h.size  = (int64_t)st.st_size;
    return true;
}

bool load(const std::string& path, const Header& want, Builder& b) {
    FILE* f = fopen(cache_path(path, ".wave").c_str(), "rb");
    if (!f) return false;
    Header h;
    bool ok = fread(&h, sizeof h, 1, f) == 1 && h.magic == want.magic && h.mtime == want.mtime && h.size == want.size;
    std::vector<WavePeak> buf(4096);
    for (uint32_t left = ok ? h.count : 0; left > 0;) {
        size_t got = fread(buf.data(), sizeof(WavePeak), std::min<size_t>(left, buf.size()), f);
        if (got == 0) break;
        for (size_t i = 0; i < got; ++i) b.put(0, buf[i]);
        left -= (uint32_t)got;
    }
    fclose(f);
    b.peak = ok ? h.peak : 0.f;
    return ok && b.n[0] == h.count;
}

void save(const std::string& path, Header h, const Builder& b) {
    std::string out = cache_path(path, ".wave"), tmp = out + ".part";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    h.count = b.n[0];
    h.peak  = b.peak;
    bool ok = fwrite(&h, sizeof h, 1, f) == 1;
    for (uint32_t i = 0; ok && i < h.count; i += WaveformData::CHUNK) {
        size_t k = std::min<uint32_t>(WaveformData::CHUNK, h.count - i);
        ok = fwrite(&b.w.at(0, i), sizeof(WavePeak), k, f) == k;
    }
    ok = fclose(f) == 0 && ok;
    if (ok) rename(tmp.c_str(), out.c_str());
    else    remove(tmp.c_str());
}

// ── Decode ───────────────────────────────────────────────────────────────────

// False when the file could not be read to the end, so the result is not kept.
bool decode(const std::string& path, Builder& b) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return false;
    AVCodecContext* dec = nullptr;
    SwrContext* swr = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* frame = nullptr;
    bool ok = false;
    do {
        if (avformat_find_stream_info(fmt, nullptr) < 0) break;
        int idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (idx < 0) { ok = true; break; }             // no sound is a valid answer
        for (unsigned i = 0; i < fmt->nb_streams; ++i)
            if ((int)i != idx) fmt->streams[i]->discard = AVDISCARD_ALL;
        const AVCodec* codec = avcodec_find_decoder(fmt->streams[idx]->codecpar->codec_id);
        if (!codec) break;
        dec = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(dec, fmt->streams[idx]->codecpar);
        if (avcodec_open2(dec, codec, nullptr) < 0) break;
        const int sr = dec->sample_rate, ch = dec->ch_layout.nb_channels;
        if (sr <= 0 || ch <= 0) break;
        // Same rate and channels, only the sample format changes: peaks are of
        // the samples as they are, and channels never cancel each other out.
        if (swr_alloc_set_opts2(&swr, &dec->ch_layout, AV_SAMPLE_FMT_FLT, sr,
                                &dec->ch_layout, dec->sample_fmt, sr, 0, nullptr) < 0 || swr_init(swr) < 0) break;
        pkt = av_packet_alloc();
        frame = av_frame_alloc();

        std::vector<float> pcm;
        const double step = (double)sr / WaveformData::RATE;     // samples per bucket
        int64_t at = 0;
        double next = step;
        float lo = 0.f, hi = 0.f, sum = 0.f;
        int in_bucket = 0;
        uint32_t shown = 0;
        bool room = true;
        auto drain = [&] {
            while (room && avcodec_receive_frame(dec, frame) == 0) {
                pcm.resize((size_t)frame->nb_samples * ch);
                uint8_t* out = (uint8_t*)pcm.data();
                int got = swr_convert(swr, &out, frame->nb_samples, (const uint8_t**)frame->extended_data, frame->nb_samples);
                const float* p = pcm.data();
                for (int i = 0; i < got && room; ++i, p += ch) {
                    float sq = 0.f;
                    for (int c = 0; c < ch; ++c) {
                        lo = std::min(lo, p[c]);
                        hi = std::max(hi, p[c]);
                        sq += p[c] * p[c];
                    }
                    sum += sq / (float)ch;
                    ++in_bucket;
                    if ((double)++at >= next) {
                        next += step;
                        b.peak = std::max(b.peak, std::max(-lo, hi));
                        room = b.put(0, {squash(lo), squash(hi), squash_rms(sqrtf(sum / (float)in_bucket))});
                        lo = hi = sum = 0.f;
                        in_bucket = 0;
                    }
                }
                if (b.n[0] - shown > 30000) { b.publish(); shown = b.n[0]; }
            }
        };
        while (room && !g_shutdown && av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == idx) { avcodec_send_packet(dec, pkt); drain(); }
            av_packet_unref(pkt);
        }
        avcodec_send_packet(dec, nullptr);
        drain();
        ok = !g_shutdown;
    } while (false);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    swr_free(&swr);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return ok;
}

void worker() {
    for (;;) {
        Job job;
        {
            std::unique_lock lk(s_mu);
            s_cv.wait(lk, [] { return !s_jobs.empty(); });
            job = std::move(s_jobs.front());
            s_jobs.pop_front();
        }
        Builder b{*job.data};
        Header h;
        if (stamp(job.path, h)) {
            if (!load(job.path, h, b)) {
                std::fill(std::begin(b.n), std::end(b.n), 0u);
                b.peak = 0.f;
                if (decode(job.path, b)) save(job.path, h, b);
            }
        }
        b.publish();
        job.data->done = true;
        --s_pending;
    }
}

}  // namespace

const WaveformData* waveform_get(const std::string& path) {
    auto& w = s_waves[path];
    if (!w) {
        w = std::make_unique<WaveformData>();
        ++s_pending;
        {
            std::lock_guard lk(s_mu);
            s_jobs.push_back({path, w.get()});
        }
        if (s_workers < 2) { std::thread(worker).detach(); ++s_workers; }
        s_cv.notify_one();
    }
    return w.get();
}

bool waveform_busy() { return s_pending > 0; }

#endif  // PMS_HAS_FFMPEG
