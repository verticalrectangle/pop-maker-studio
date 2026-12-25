// Thumbnail textures (decoded off the UI thread) and the cards that show them.
#include "kit_internal.h"
#include "../../gl_compat.h"
#include "stb_image.h"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <vector>

namespace kit {

namespace {

struct Stamp {
    long long mtime_ns = 0, size = -1;      // size -1 = no such file
    bool operator==(const Stamp&) const = default;
};

Stamp stamp_of(const std::string& path) {
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
#ifdef __APPLE__
    const auto& t = st.st_mtimespec;
#else
    const auto& t = st.st_mtim;
#endif
    return {(long long)t.tv_sec * 1000000000ll + t.tv_nsec, (long long)st.st_size};
}

struct Entry {
    GLuint tex = 0;
    int w = 0, h = 0, max_px = 0;
    Stamp seen;              // the file version requested last
    double checked = -1.0;   // when the file was last compared
    int last_used = 0;
    bool pending = false, failed = false;
};

struct Job { std::string path; int max_px; Stamp stamp; };
struct Done { std::string path; Stamp stamp; int w = 0, h = 0; std::vector<unsigned char> rgba; };

std::unordered_map<std::string, Entry> s_entries;
std::mutex s_mu;
std::condition_variable s_cv;
std::deque<Job> s_jobs;
std::vector<Done> s_done;
std::vector<std::thread> s_workers;
int s_in_flight = 0;
bool s_stop = false;

// Area average down to fit max_px on the long side.
void shrink(const unsigned char* src, int sw, int sh, int max_px, Done& out) {
    float k = std::min(1.f, (float)max_px / (float)std::max(sw, sh));
    int w = std::max(1, (int)(sw * k + 0.5f)), h = std::max(1, (int)(sh * k + 0.5f));
    out.w = w; out.h = h;
    out.rgba.resize((size_t)w * h * 4);
    for (int y = 0; y < h; ++y) {
        int y0 = (int)((long long)y * sh / h), y1 = std::max(y0 + 1, (int)((long long)(y + 1) * sh / h));
        for (int x = 0; x < w; ++x) {
            int x0 = (int)((long long)x * sw / w), x1 = std::max(x0 + 1, (int)((long long)(x + 1) * sw / w));
            unsigned sum[4] = {};
            for (int yy = y0; yy < y1; ++yy) {
                const unsigned char* p = src + ((size_t)yy * sw + x0) * 4;
                for (int xx = x0; xx < x1; ++xx, p += 4)
                    for (int c = 0; c < 4; ++c) sum[c] += p[c];
            }
            unsigned n = (unsigned)((y1 - y0) * (x1 - x0));
            for (int c = 0; c < 4; ++c) out.rgba[((size_t)y * w + x) * 4 + c] = (unsigned char)((sum[c] + n / 2) / n);
        }
    }
}

void worker() {
    for (;;) {
        Job job;
        {
            std::unique_lock lk(s_mu);
            s_cv.wait(lk, [] { return s_stop || !s_jobs.empty(); });
            if (s_stop) return;
            job = std::move(s_jobs.front());
            s_jobs.pop_front();
        }
        Done d{.path = job.path, .stamp = job.stamp, .rgba = {}};
        int w = 0, h = 0, ch = 0;
        if (unsigned char* px = stbi_load(job.path.c_str(), &w, &h, &ch, 4)) {
            shrink(px, w, h, job.max_px, d);
            stbi_image_free(px);
        }
        std::lock_guard lk(s_mu);
        s_done.push_back(std::move(d));
    }
}

}  // namespace

void thumbs_begin_frame() {
    // Upload what the workers finished; a few per frame keeps scrolling smooth.
    std::vector<Done> ready;
    {
        std::lock_guard lk(s_mu);
        size_t n = std::min<size_t>(s_done.size(), 6);
        ready.assign(std::make_move_iterator(s_done.begin()), std::make_move_iterator(s_done.begin() + (long)n));
        s_done.erase(s_done.begin(), s_done.begin() + (long)n);
    }
    for (Done& d : ready) {
        --s_in_flight;
        auto it = s_entries.find(d.path);
        if (it == s_entries.end()) continue;
        Entry& e = it->second;
        if (d.stamp != e.seen) continue;     // a newer request is on its way
        e.pending = false;
        e.failed = d.rgba.empty();
        if (e.failed) continue;
        if (!e.tex) glGenTextures(1, &e.tex);
        glBindTexture(GL_TEXTURE_2D, e.tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, d.w, d.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, d.rgba.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        e.w = d.w; e.h = d.h;
    }

    int frame = ImGui::GetFrameCount();
    if (frame % 256 == 0 && s_entries.size() > 300) {
        for (auto it = s_entries.begin(); it != s_entries.end();) {
            if (frame - it->second.last_used > 1200 && !it->second.pending) {
                if (it->second.tex) glDeleteTextures(1, &it->second.tex);
                it = s_entries.erase(it);
            } else ++it;
        }
    }
}

void thumbs_shutdown() {
    {
        std::lock_guard lk(s_mu);
        s_stop = true;
    }
    s_cv.notify_all();
    for (auto& t : s_workers) t.join();
    s_workers.clear();
}

bool thumbs_busy() { return s_in_flight > 0; }

Thumb thumb(const std::string& path, int max_px) {
    Entry& e = s_entries[path];
    e.last_used = ImGui::GetFrameCount();
    // Compare with the file on disk twice a second: a poster rewritten by a
    // save, or a still that finished converting, shows up on its own.
    double now = ImGui::GetTime();
    if (e.checked < 0.0 || now - e.checked > 0.5) {
        e.checked = now;
        Stamp s = stamp_of(path);
        if (s != e.seen || max_px > e.max_px) {
            e.seen = s;
            e.max_px = std::max(e.max_px, max_px);
            e.failed = false;
            if (s.size > 0) {
                if (s_workers.empty())
                    for (int i = 0; i < 2; ++i) s_workers.emplace_back(worker);
                e.pending = true;
                ++s_in_flight;
                {
                    std::lock_guard lk(s_mu);
                    s_jobs.push_back({path, e.max_px, s});
                }
                s_cv.notify_one();
            } else {
                e.pending = false;
            }
        }
    }
    Thumb t;
    if (e.tex && e.seen.size > 0 && !e.failed) {
        t.tex = (ImTextureID)(intptr_t)e.tex;
        t.w = (float)e.w; t.h = (float)e.h;
        t.state = ThumbState::Ready;
    } else {
        t.state = e.pending ? ThumbState::Loading : ThumbState::Missing;
    }
    return t;
}

void draw_thumb(ImDrawList* dl, const Thumb& t, ImVec2 min, ImVec2 max, float rounding, Icon placeholder) {
    ImGuiID id = ImGui::GetID("thumb");
    float shown = anim(id, t.state == ThumbState::Ready, motion::normal);
    if (shown < 1.f || t.state != ThumbState::Ready) {
        dl->AddRectFilled(min, max, ImGui::GetColorU32(color::raised), rounding);
        float s = ImClamp(std::min(max.x - min.x, max.y - min.y) * 0.3f, 14.f, 28.f);
        if (t.state == ThumbState::Missing)
            draw_icon(dl, placeholder, {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f}, s, color::text_off);
    }
    if (t.state != ThumbState::Ready || t.h <= 0.f || max.y <= min.y) return;
    float img = t.w / t.h, box = (max.x - min.x) / (max.y - min.y), su = 1.f, sv = 1.f;
    if (img > box) su = box / img;
    else           sv = img / box;
    dl->AddImageRounded(t.tex, min, max, {0.5f - su * 0.5f, 0.5f - sv * 0.5f}, {0.5f + su * 0.5f, 0.5f + sv * 0.5f},
                        ImGui::GetColorU32(fade(IM_COL32_WHITE, shown)), rounding);
}

// ── Cards ────────────────────────────────────────────────────────────────────

static float text_block_h(const Card& c) {
    return (c.title.empty() ? 0.f : 22.f) + (c.subtitle.empty() ? 0.f : 17.f) + (c.title.empty() ? 0.f : 3.f);
}

CardEvent card_begin(const char* id, const Card& c) {
    CardEvent e;
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    ImVec2 p = win->DC.CursorPos;
    float pic_h = c.picture_h > 0.f ? c.picture_h : c.h - text_block_h(c);
    e.pic_min = p;
    e.pic_max = {p.x + c.w, p.y + pic_h};
    if (win->SkipItems) return e;
    if (c.addable) ImGui::SetNextItemAllowOverlap();
    if (c.disabled) ImGui::BeginDisabled();
    e.clicked = ImGui::InvisibleButton(id, {c.w, c.h});
    if (c.disabled) ImGui::EndDisabled();
    e.hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
    e.double_clicked = e.hovered && ImGui::IsMouseDoubleClicked(0);
    e.context = e.hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right);
    return e;
}

// Round button over a card's picture. The card stays the last item.
static bool card_button(const char* name, ImVec2 c, int uid, Icon ic, const char* tip_text, bool on, bool card_hovered) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImGuiLastItemData keep = GImGui->LastItemData;
    ImGui::PushID(uid);
    ImGuiID id = ImGui::GetID(name);
    ImRect bb({c.x - 14.f, c.y - 14.f}, {c.x + 14.f, c.y + 14.f});
    bool hov = false, held = false, hit = false;
    // While it is pressed the card under it no longer counts as hovered.
    if ((card_hovered || GImGui->ActiveId == id) && ImGui::ItemAdd(bb, id)) hit = ImGui::ButtonBehavior(bb, id, &hov, &held);
    float show = anim(id, card_hovered || hov || on), h = anim(id + 1, hov);
    if (show > 0.f) {
        win->DrawList->AddCircleFilled(c, 12.f, ImGui::GetColorU32(fade(mix(hex(0x0A0A0C, 0.78f), color::accent, h), show)));
        draw_icon(win->DrawList, ic, c, 14.f, fade(mix(on ? color::accent : color::text, color::on_accent, h), show), on);
        if (hov) tip(tip_text);
    }
    ImGui::PopID();
    GImGui->LastItemData = keep;
    return hit;
}
bool card_add(ImVec2 card_min, float card_w, int uid, bool card_hovered) {
    return card_button("add", {card_min.x + card_w - 18.f, card_min.y + 18.f}, uid, ico::plus, "Add at playhead", false, card_hovered);
}
bool card_star(ImVec2 card_min, int uid, bool on, bool card_hovered) {
    return card_button("star", {card_min.x + 18.f, card_min.y + 18.f}, uid, ico::star, on ? "Remove from favorites" : "Add to favorites", on, card_hovered);
}

void card_end(const CardEvent& e, const Card& c) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return;
    ImDrawList* dl = win->DrawList;
    ImGuiID id = GImGui->LastItemData.ID;
    float h = anim(id, e.hovered && !c.disabled);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (c.disabled ? ImGui::GetStyle().DisabledAlpha : 1.f));
    if (c.selected)
        dl->AddRect(e.pic_min, e.pic_max, ImGui::GetColorU32(color::accent), radius::m, 0, 2.f);
    else if (h > 0.f)
        dl->AddRect(e.pic_min, e.pic_max, ImGui::GetColorU32(fade(hex(0xFFFFFF), 0.35f * h)), radius::m, 0, 1.5f);
    if (c.badge) {
        float w = text_width(Text::NumSmall, c.badge) + 10.f;
        ImVec2 b{e.pic_max.x - 5.f, e.pic_max.y - 5.f}, a{b.x - w, b.y - 18.f};
        dl->AddRectFilled(a, b, ImGui::GetColorU32(hex(0x0A0A0C, 0.72f)), radius::s);
        draw_text(dl, Text::NumSmall, a, b, color::text, c.badge, Align::Center);
    }
    float y = e.pic_max.y + 3.f;
    bool cut = false;
    if (!c.title.empty()) {
        cut = draw_text(dl, Text::Label, {e.pic_min.x + 1.f, y}, {e.pic_max.x, y + 22.f},
                        c.selected ? color::accent : mix(color::text_2, color::text, h), c.title);
        y += 21.f;
    }
    if (!c.subtitle.empty())
        cut |= draw_text(dl, Text::Caption, {e.pic_min.x + 1.f, y}, {e.pic_max.x, y + 17.f}, color::text_3, c.subtitle);
    ImGui::PopStyleVar();
    if (cut && !ImGui::IsItemActive()) {
        std::string full(c.title);
        if (!c.subtitle.empty()) { full += '\n'; full += c.subtitle; }
        tip(full.c_str());
    }
}

CardEvent card(const char* id, const Card& c, const Thumb* t) {
    CardEvent e = card_begin(id, c);
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return e;
    ImGuiID item = GImGui->LastItemData.ID;
    ImGui::PushID((int)item);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (c.disabled ? ImGui::GetStyle().DisabledAlpha : 1.f));
    draw_thumb(win->DrawList, t ? *t : Thumb{}, e.pic_min, e.pic_max, radius::m, c.placeholder);
    ImGui::PopStyleVar();
    ImGui::PopID();
    card_end(e, c);
    if (c.addable && card_add(e.pic_min, c.w, (int)item, e.hovered)) { e.add = true; e.clicked = false; }
    return e;
}

Grid::Grid(float min_w, float gap, float avail) : gap_(gap) {
    float a = avail > 0.f ? avail : ImGui::GetContentRegionAvail().x;
    cols_ = std::max(1, (int)((a + gap) / (min_w + gap)));
    w_ = std::floor((a + gap) / (float)cols_ - gap);
    x0_ = ImGui::GetCursorPosX();
}

void Grid::next() {
    if (i_ > 0 && i_ % cols_) ImGui::SameLine();
    // Not SameLine(x): inside a group that offset counts from the group.
    ImGui::SetCursorPosX(x0_ + (float)(i_ % cols_) * (w_ + gap_));
    ++i_;
}

}  // namespace kit
