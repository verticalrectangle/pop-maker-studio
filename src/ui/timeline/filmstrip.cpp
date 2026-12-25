// Frames of video clips for the timeline. Workers decode them, a pack file per
// source keeps them between runs, and a few atlas textures hold the ones in use.
// The UI thread only looks tiles up and uploads finished ones.
#include "filmstrip.h"
#include "../../gl_compat.h"
#include "../../paths.h"
#include "../../proxy.h"
#include <turbojpeg.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libswscale/swscale.h>
}

namespace tl {

namespace {

constexpr int TICKS   = 32;                 // tile times are whole 1/32 s
constexpr int TILE_H  = 128;                // height on disk; small rows use half
constexpr int PAGE    = 2048;
constexpr int PAGES   = 8;                  // 8 pages of 2048x1024 = 64 MB
constexpr int UPLOADS = 12;                 // per UI frame

using Rgba = std::vector<unsigned char>;

// ── Pack file: every tile of one source ──────────────────────────────────────

struct Pack {
    struct Rec { int64_t at; uint32_t len; bool exact; };
    struct Head { uint32_t magic = 0x314D4C46u; uint16_t w = 0, h = 0; int64_t mtime = 0, size = 0; };   // "FLM1"
    std::mutex mu;
    int fd = -1;
    int w = 0;                              // tile width, 0 until the first tile
    int64_t end = 0;
    std::unordered_map<int, Rec> recs;

    explicit Pack(const std::string& path) {
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0) return;
        want_.mtime = (int64_t)st.st_mtime;
        want_.size  = (int64_t)st.st_size;
        want_.h     = TILE_H;
        fd = ::open(cache_path(path, ".film").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return;
        Head h;
        if (pread(fd, &h, sizeof h, 0) == (ssize_t)sizeof h && h.magic == want_.magic && h.h == TILE_H && h.w > 0 &&
            h.mtime == want_.mtime && h.size == want_.size) {
            w = h.w;
            int64_t size = lseek(fd, 0, SEEK_END), at = sizeof h;
            uint32_t r[2];
            while (pread(fd, r, sizeof r, at) == (ssize_t)sizeof r && at + (int64_t)sizeof r + r[1] <= size) {
                recs[(int)(r[0] >> 1)] = {at + (int64_t)sizeof r, r[1], (r[0] & 1u) != 0};
                at += (int64_t)sizeof r + r[1];
            }
            end = at;
        }
        if (ftruncate(fd, end) != 0) { ::close(fd); fd = -1; }
    }
    ~Pack() { if (fd >= 0) ::close(fd); }

    bool read(int key, bool need_exact, std::vector<unsigned char>& jpg, bool& exact) {
        std::lock_guard lk(mu);
        auto it = recs.find(key);
        if (it == recs.end() || (need_exact && !it->second.exact)) return false;
        jpg.resize(it->second.len);
        exact = it->second.exact;
        return pread(fd, jpg.data(), jpg.size(), it->second.at) == (ssize_t)jpg.size();
    }
    void write(int key, bool exact, int tile_w, const unsigned char* jpg, uint32_t len) {
        std::lock_guard lk(mu);
        if (fd < 0) return;
        if (end == 0) {
            want_.w = (uint16_t)(w = tile_w);
            if (pwrite(fd, &want_, sizeof want_, 0) != (ssize_t)sizeof want_) return;
            end = sizeof want_;
        }
        uint32_t r[2] = {(uint32_t)key << 1 | (exact ? 1u : 0u), len};
        if (pwrite(fd, r, sizeof r, end) != (ssize_t)sizeof r || pwrite(fd, jpg, len, end + (int64_t)sizeof r) != (ssize_t)len) return;
        recs[key] = {end + (int64_t)sizeof r, len, exact};
        end += (int64_t)sizeof r + len;
    }

private:
    Head want_;
};

// ── Decoder ──────────────────────────────────────────────────────────────────

struct Decoder {
    std::string path;
    bool proxy = false;                     // every frame is a keyframe
    AVFormatContext* fmt = nullptr;
    AVCodecContext* dec = nullptr;
    SwsContext* sws = nullptr;
    AVFrame* frame = nullptr;
    AVFrame* held = nullptr;                // the last decoded picture
    AVPacket* pkt = nullptr;
    int idx = -1, turn = 0;                 // clockwise quarter turns
    double base = 0.0, held_at = -1.0, held_end = -1.0;
    bool ok = false;

    Decoder(const std::string& source, bool use_proxy) : path(source), proxy(use_proxy) {
        const std::string file = proxy ? proxy_interm_path(source) : source;
        if (avformat_open_input(&fmt, file.c_str(), nullptr, nullptr) < 0) return;
        if (avformat_find_stream_info(fmt, nullptr) < 0) return;
        const AVCodec* codec = nullptr;
        idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        if (idx < 0 || !codec) return;
        AVStream* st = fmt->streams[idx];
        for (unsigned i = 0; i < fmt->nb_streams; ++i)
            if ((int)i != idx) fmt->streams[i]->discard = AVDISCARD_ALL;
        dec = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(dec, st->codecpar);
        dec->thread_count = 2;
        dec->skip_loop_filter = AVDISCARD_ALL;      // invisible at this size
        if (avcodec_open2(dec, codec, nullptr) < 0) return;
        for (int i = 0; i < st->codecpar->nb_coded_side_data; ++i) {
            const AVPacketSideData& sd = st->codecpar->coded_side_data[i];
            if (sd.type == AV_PKT_DATA_DISPLAYMATRIX && sd.size >= 9 * sizeof(int32_t)) {
                double a = -av_display_rotation_get((const int32_t*)sd.data);
                turn = ((int)lrint(a / 90.0) % 4 + 4) % 4;
            }
        }
        base = st->start_time != AV_NOPTS_VALUE ? (double)st->start_time * av_q2d(st->time_base) : 0.0;
        frame = av_frame_alloc();
        held = av_frame_alloc();
        pkt = av_packet_alloc();
        ok = true;
    }
    ~Decoder() {
        sws_freeContext(sws);
        av_frame_free(&frame);
        av_frame_free(&held);
        av_packet_free(&pkt);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
    }

    void seek(double t) {
        AVStream* st = fmt->streams[idx];
        av_seek_frame(fmt, idx, (int64_t)((t + base) / av_q2d(st->time_base)), AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(dec);
        held_at = held_end = -1.0;
    }

    // Moves `held` to the frame shown at `t`. `exact` is false when a long
    // stretch without keyframes ran out of time and an earlier frame was kept.
    bool grab(double t, bool& exact) {
        exact = true;
        if (held_at >= 0.0 && t >= held_at && t < held_end) return true;
        if (held_at < 0.0 || t < held_at || t - held_end > (proxy ? 0.0 : 2.0)) seek(t);
        AVStream* st = fmt->streams[idx];
        const double tb = av_q2d(st->time_base);
        double fps = av_q2d(st->avg_frame_rate);
        const double dur = fps > 0.1 ? 1.0 / fps : 1.0 / 30.0;
        const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        bool eof = false;
        for (;;) {
            int r = avcodec_receive_frame(dec, frame);
            if (r == 0) {
                double at = frame->best_effort_timestamp != AV_NOPTS_VALUE ? (double)frame->best_effort_timestamp * tb - base
                                                                           : held_end;
                av_frame_unref(held);
                av_frame_move_ref(held, frame);
                held_at = std::max(at, 0.0);
                held_end = held_at + dur;
                if (held_end > t + 1e-4) return true;
                if (std::chrono::steady_clock::now() > limit) { exact = false; return true; }
                continue;
            }
            if (r != AVERROR(EAGAIN) || eof) return held->data[0] != nullptr && held_at >= 0.0;   // past the end: the last frame stays
            for (;;) {
                if (av_read_frame(fmt, pkt) < 0) { avcodec_send_packet(dec, nullptr); eof = true; break; }
                bool mine = pkt->stream_index == idx;
                if (mine) avcodec_send_packet(dec, pkt);
                av_packet_unref(pkt);
                if (mine) break;
            }
        }
    }

    // `held` scaled to TILE_H, upright.
    int picture(Rgba& out) {
        double sar = held->sample_aspect_ratio.num > 0 ? av_q2d(held->sample_aspect_ratio) : 1.0;
        double aspect = (double)held->width * sar / (double)std::max(1, held->height);
        if (turn & 1) aspect = 1.0 / aspect;
        int w = std::clamp((int)lrint(TILE_H * aspect), 48, 384) & ~1;
        int sw = turn & 1 ? TILE_H : w, sh = turn & 1 ? w : TILE_H;
        sws = sws_getCachedContext(sws, held->width, held->height, (AVPixelFormat)held->format, sw, sh, AV_PIX_FMT_RGBA,
                                   SWS_AREA, nullptr, nullptr, nullptr);
        if (!sws) return 0;
        Rgba px((size_t)sw * sh * 4);
        uint8_t* dst[4] = {px.data()};
        int stride[4] = {sw * 4};
        sws_scale(sws, held->data, held->linesize, 0, held->height, dst, stride);
        if (turn == 0) { out = std::move(px); return w; }
        out.resize(px.size());
        const uint32_t* s = (const uint32_t*)px.data();
        uint32_t* d = (uint32_t*)out.data();
        for (int y = 0; y < TILE_H; ++y)
            for (int x = 0; x < w; ++x) {
                int sx = turn == 1 ? y : turn == 2 ? w - 1 - x : sw - 1 - y;
                int sy = turn == 1 ? sh - 1 - x : turn == 2 ? TILE_H - 1 - y : x;
                d[y * w + x] = s[sy * sw + sx];
            }
        return w;
    }
};

// ── Shared between the UI thread and the workers ─────────────────────────────

struct Want { std::string path; int key; bool half; };
struct Done { Want want; int w = 0, h = 0; bool exact = false; uint64_t epoch = 0; Rgba px; };

std::mutex s_mu;
std::condition_variable s_cv;
std::vector<Want> s_wants;                 // what the last drawn frame was missing, in screen order
std::vector<Want> s_busy;                  // taken by a worker, or waiting for upload
std::vector<Done> s_done;
std::map<std::string, std::shared_ptr<Pack>> s_packs;

bool same(const Want& a, const Want& b) { return a.key == b.key && a.half == b.half && a.path == b.path; }

void halve(Rgba& px, int& w, int& h) {
    Rgba o((size_t)(w / 2) * (h / 2) * 4);
    for (int y = 0; y < h / 2; ++y)
        for (int x = 0; x < w / 2; ++x)
            for (int c = 0; c < 4; ++c) {
                const unsigned char* p = &px[((size_t)(y * 2) * w + x * 2) * 4 + c];
                o[((size_t)y * (w / 2) + x) * 4 + c] = (unsigned char)((p[0] + p[4] + p[w * 4] + p[w * 4 + 4] + 2) >> 2);
            }
    px = std::move(o);
    w /= 2; h /= 2;
}

void worker() {
    tjhandle enc = tjInitCompress(), jd = tjInitDecompress();
    std::unique_ptr<Decoder> dec;
    std::string last;
    std::vector<unsigned char> jpg;
    for (;;) {
        Done d;
        std::shared_ptr<Pack> pack;
        {
            std::unique_lock lk(s_mu);
            while (s_wants.empty()) {
                // A decoder of a large video holds a lot of memory: let it go when idle.
                if (s_cv.wait_for(lk, std::chrono::seconds(4)) == std::cv_status::timeout && dec) { lk.unlock(); dec.reset(); lk.lock(); }
            }
            if (g_shutdown) return;
            // Stay on the open file when it still has something to do.
            auto it = std::find_if(s_wants.begin(), s_wants.end(), [&](const Want& w) { return w.path == last; });
            if (it == s_wants.end()) it = s_wants.begin();
            d.want = std::move(*it);
            s_wants.erase(it);
            s_busy.push_back(d.want);
            auto& p = s_packs[d.want.path];
            if (!p) p = std::make_shared<Pack>(d.want.path);
            pack = p;
        }
        last = d.want.path;
        d.epoch = proxy_ready_epoch();
        const bool proxy = proxy_is_ready(d.want.path);
        if (pack->read(d.want.key, proxy, jpg, d.exact)) {
            int sub = 0, cs = 0;
            if (tjDecompressHeader3(jd, jpg.data(), jpg.size(), &d.w, &d.h, &sub, &cs) == 0) {
                d.px.resize((size_t)d.w * d.h * 4);
                if (tjDecompress2(jd, jpg.data(), jpg.size(), d.px.data(), d.w, d.w * 4, d.h, TJPF_RGBA, TJFLAG_FASTDCT) != 0) d.px.clear();
            }
        }
        if (d.px.empty()) {
            if (!dec || dec->path != d.want.path || dec->proxy != proxy) dec = std::make_unique<Decoder>(d.want.path, proxy);
            if (dec->ok && dec->grab((double)d.want.key / TICKS, d.exact)) {
                d.w = dec->picture(d.px);
                d.h = TILE_H;
                unsigned char* out = nullptr;
                unsigned long len = 0;
                if (d.w > 0 && tjCompress2(enc, d.px.data(), d.w, d.w * 4, d.h, TJPF_RGBA, &out, &len, TJSAMP_420, 82, TJFLAG_FASTDCT) == 0)
                    pack->write(d.want.key, d.exact, d.w, out, (uint32_t)len);
                tjFree(out);
            }
        }
        if (d.want.half && !d.px.empty()) halve(d.px, d.w, d.h);
        std::lock_guard lk(s_mu);
        s_done.push_back(std::move(d));
    }
}

// ── Textures ─────────────────────────────────────────────────────────────────

struct Tile { int page = -1, slot = 0, used = 0; double born = 0.0; uint64_t epoch = 0; bool exact = false; };

struct Page {
    GLuint tex = 0;
    int w = 0, h = 0, cols = 0;             // cell size
    int used = 0;                           // last frame any cell was drawn
    std::vector<Tile*> cells;
};

struct Source {
    std::map<int, Tile> tiles;              // by time; a failed tile has no page
    float aspect = 0.f;
};

std::unordered_map<std::string, Source> s_sources[2];   // full and half height
std::vector<Page> s_pages;
std::vector<Want> s_next;                  // collected while drawing
int s_workers = 0;
double s_fade_until = 0.0;

int reserve_cell(int w, int h, Tile* t, int& slot) {
    const int now = ImGui::GetFrameCount();
    int best = -1, best_slot = 0, oldest = now - 1;
    for (int p = 0; p < (int)s_pages.size(); ++p) {
        Page& pg = s_pages[(size_t)p];
        if (pg.w != w || pg.h != h) continue;
        for (int i = 0; i < (int)pg.cells.size(); ++i) {
            if (!pg.cells[(size_t)i]) { best = p; best_slot = i; oldest = -1; break; }
            if (pg.cells[(size_t)i]->used < oldest) { oldest = pg.cells[(size_t)i]->used; best = p; best_slot = i; }
        }
        if (oldest < 0) break;
    }
    if (oldest >= 0) {                      // no free cell: a new page, or the page nobody looks at
        int p = -1;
        if ((int)s_pages.size() < PAGES) { p = (int)s_pages.size(); s_pages.emplace_back(); }
        else if (best < 0) {
            for (int i = 0; i < (int)s_pages.size(); ++i)
                if (s_pages[(size_t)i].used < now - 2 && (p < 0 || s_pages[(size_t)i].used < s_pages[(size_t)p].used)) p = i;
            if (p < 0) return -1;
            for (Tile* c : s_pages[(size_t)p].cells) if (c) c->page = -2;
        }
        if (p >= 0) {
            Page& pg = s_pages[(size_t)p];
            pg.w = w; pg.h = h; pg.cols = PAGE / w;
            pg.cells.assign((size_t)(pg.cols * (PAGE / 2 / h)), nullptr);
            if (!pg.tex) {
                glGenTextures(1, &pg.tex);
                glBindTexture(GL_TEXTURE_2D, pg.tex);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, PAGE, PAGE / 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            }
            best = p; best_slot = 0;
        }
    }
    if (best < 0) return -1;
    Tile*& cell = s_pages[(size_t)best].cells[(size_t)best_slot];
    if (cell) cell->page = -2;              // evicted: ask again when it is needed
    cell = t;
    slot = best_slot;
    return best;
}

}  // namespace

void film_begin_frame() {
    std::vector<Done> ready;
    {
        std::lock_guard lk(s_mu);
        size_t n = std::min<size_t>(s_done.size(), UPLOADS);
        ready.assign(std::make_move_iterator(s_done.begin()), std::make_move_iterator(s_done.begin() + (long)n));
        s_done.erase(s_done.begin(), s_done.begin() + (long)n);
        for (const Done& d : ready) std::erase_if(s_busy, [&](const Want& w) { return same(w, d.want); });
        std::erase_if(s_next, [&](const Want& w) {
            return std::any_of(s_busy.begin(), s_busy.end(), [&](const Want& b) { return same(w, b); }) ||
                   std::any_of(ready.begin(), ready.end(), [&](const Done& d) { return same(w, d.want); });
        });
        // Only the latest view counts: whatever scrolled or zoomed away is dropped.
        s_wants.swap(s_next);
        while (s_workers < 2 && !s_wants.empty()) { std::thread(worker).detach(); ++s_workers; }
        if (!s_wants.empty()) s_cv.notify_all();
    }
    s_next.clear();
    if (ready.empty()) return;
    const double now = ImGui::GetTime();
    for (Done& d : ready) {
        Source& src = s_sources[d.want.half ? 1 : 0][d.want.path];
        Tile& t = src.tiles[d.want.key];
        const bool had = t.page >= 0;
        t.epoch = d.epoch;
        if (d.px.empty()) continue;
        t.exact = d.exact;
        src.aspect = (float)d.w / (float)d.h;
        if (had) s_pages[(size_t)t.page].cells[(size_t)t.slot] = nullptr;
        t.used = ImGui::GetFrameCount();
        t.page = reserve_cell(d.w, d.h, &t, t.slot);
        if (t.page < 0) { t.page = -2; continue; }
        const Page& pg = s_pages[(size_t)t.page];
        glBindTexture(GL_TEXTURE_2D, pg.tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, t.slot % pg.cols * pg.w, t.slot / pg.cols * pg.h, d.w, d.h, GL_RGBA, GL_UNSIGNED_BYTE, d.px.data());
        if (!had) { t.born = now; s_fade_until = now + 0.12; }
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

bool film_busy() {
    std::lock_guard lk(s_mu);
    return !s_wants.empty() || !s_busy.empty() || !s_next.empty() || ImGui::GetTime() < s_fade_until;
}

void film_draw(ImDrawList* dl, const Film& f) {
    const float h = f.y1 - f.y0;
    if (h < 4.f || f.x1 <= f.x0 || f.path->empty()) return;
    const bool half = h * ImGui::GetIO().DisplayFramebufferScale.y <= TILE_H / 2 + 8;
    Source& src = s_sources[half ? 1 : 0][*f.path];
    const float cw = 1.f - f.crop_l - f.crop_r, ch = 1.f - f.crop_t - f.crop_b;
    const float aspect = (src.aspect > 0.f ? src.aspect : 16.f / 9.f) * cw / std::max(ch, 0.05f);
    const float tile_w = std::max(h * aspect, 12.f);
    const double per_px = f.speed / f.zoom;                    // source seconds per UI unit
    // Tiles are anchored to the start of the source, so trimming an edge
    // uncovers pictures instead of sliding them.
    const double x_zero = f.clip_x0 - f.in_point / per_px;
    int step = 1;
    while (step * 2 <= tile_w * per_px * TICKS) step *= 2;

    const int frame = ImGui::GetFrameCount();
    const double now = ImGui::GetTime();
    const uint64_t epoch = proxy_ready_epoch();
    const long first = (long)std::floor((f.x0 - x_zero) / tile_w);
    const float right = std::min(f.x1, f.clip_x1);
    for (long i = first;; ++i) {
        const float tx0 = (float)(x_zero + (double)i * tile_w), tx1 = tx0 + tile_w;
        const float a = std::max({tx0, f.x0, f.clip_x0}), b = std::min(tx1, right);
        if (tx0 >= right) break;
        if (b - a < 0.25f) continue;
        double t = std::max((double)i * tile_w * per_px, (double)f.in_point);
        if (f.loop_secs > 0.f) t = std::fmod(t, (double)f.loop_secs);
        const int key = (int)(t * TICKS) / step * step;

        auto it = src.tiles.find(key);
        const bool stale = it == src.tiles.end() || it->second.page == -2 || (epoch != it->second.epoch && !it->second.exact);
        if (stale && s_next.size() < 256) s_next.push_back({*f.path, key, half});
        if (it == src.tiles.end() || it->second.page < 0) {
            // Until it arrives, the closest picture we have.
            auto hi = src.tiles.lower_bound(key), best = src.tiles.end();
            int gap = 1 << 30;
            for (auto q = hi; q != src.tiles.end() && q->first - key < gap; ++q) if (q->second.page >= 0) { best = q; gap = q->first - key; }
            for (auto q = hi; q != src.tiles.begin();) { --q; if (key - q->first >= gap) break; if (q->second.page >= 0) { best = q; break; } }
            it = best;
            if (it == src.tiles.end()) continue;
        }
        Tile& tile = it->second;
        Page& pg = s_pages[(size_t)tile.page];
        tile.used = pg.used = frame;
        // Half a texel in, so neighbours in the atlas never bleed.
        const float ux = (float)(tile.slot % pg.cols * pg.w) + 0.5f, uy = (float)(tile.slot / pg.cols * pg.h) + 0.5f;
        const float uw = (float)pg.w - 1.f, uh = (float)pg.h - 1.f;
        auto u_at = [&](float x) {
            float k = f.crop_l + (x - tx0) / tile_w * cw;
            return (ux + (f.flip_h ? 1.f - k : k) * uw) / PAGE;
        };
        auto v_at = [&](float k) { return (uy + (f.flip_v ? 1.f - k : k) * uh) / (PAGE / 2); };
        const float alpha = (float)std::min(1.0, (now - tile.born) / 0.12);
        const ImU32 col = kit::fade(IM_COL32_WHITE, alpha);
        ImDrawFlags corners = 0;
        if (a <= f.clip_x0 + 0.5f) corners |= f.corners & ImDrawFlags_RoundCornersLeft;
        if (b >= f.clip_x1 - 0.5f) corners |= f.corners & ImDrawFlags_RoundCornersRight;
        const float v0 = v_at(f.crop_t), v1 = v_at(1.f - f.crop_b);
        // A rounded picture has soft edges all around; it reaches under its
        // neighbours so no seam shows.
        const float x0 = corners && a > f.clip_x0 + 0.5f ? a - 1.f : a, x1 = corners && b < f.clip_x1 - 0.5f ? b + 1.f : b;
        if (corners) dl->AddImageRounded((ImTextureID)(intptr_t)pg.tex, {x0, f.y0}, {x1, f.y1}, {u_at(a), v0}, {u_at(b), v1}, col, f.rounding, corners);
        else         dl->AddImage((ImTextureID)(intptr_t)pg.tex, {a, f.y0}, {b, f.y1}, {u_at(a), v0}, {u_at(b), v1}, col);
    }
}

}  // namespace tl
