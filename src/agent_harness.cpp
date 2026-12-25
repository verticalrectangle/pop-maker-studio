// agent_harness.cpp — in-app agent: OpenAI-compatible chat loop (DeepSeek by
// default) with tool calls dispatched to the app's own IPC socket. The app is
// a client of itself, so the in-app agent gets identical behavior to external
// MCP agents: auto-batch undo, quiet acks, the canvas agent pill, everything.
//
// Threading: one worker std::thread per user turn. The worker owns the wire
// history and appends display rows under s_mu; the UI thread snapshots rows
// per frame. HTTP is a curl child process (house style — ffmpeg and
// secret-tool are subprocesses too) so streaming reads are line-buffered SSE
// and Stop can SIGTERM the child.
#include "agent_harness.h"
#include "ipc_server.h"
#include "platform.h"
#include "generated/agent_tools.h"
#include "json.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <set>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/stat.h>

#include "stb_image.h"
#include "stb_image_write.h"

using json = nlohmann::json;

// ── State ─────────────────────────────────────────────────────────────────────

static std::mutex            s_mu;
static std::vector<AgentRow> s_rows;
static json                  s_wire = json::array();  // OpenAI messages history
// Env overrides are dev/test conveniences (point at a mock or local server
// without touching settings): PMS_AGENT_BASE_URL, PMS_AGENT_MODEL.
static AgentConfig           s_cfg = [] {
    AgentConfig c;
    if (const char* u = getenv("PMS_AGENT_BASE_URL")) c.base_url = u;
    if (const char* m = getenv("PMS_AGENT_MODEL"))    c.model    = m;
    return c;
}();
static std::atomic<bool>     s_running{false};
static std::atomic<bool>     s_stop{false};
static std::atomic<pid_t>    s_curl_pid{0};
static std::thread           s_worker;

// Settings → Apply & Test connection state.
static std::atomic<int>      s_test_state{0};   // 0 idle, 1 running, 2 ok, 3 fail
static std::string           s_test_msg;
static std::mutex            s_test_mu;
static std::thread           s_test_thread;

// The socket of this very window (see ipc_server.cpp).
static const char* sock_path() {
    const char* s = getenv("PMS_SOCK");
    return s && *s ? s : "/tmp/pop-maker-studio.sock";
}
// Per-turn cap on model round-trips (each can carry several tool calls).
// Runaway-loop protection, not a work limit — real editing tasks routinely
// need dozens of rounds, and the wire survives exhaustion so 'continue'
// resumes where the turn stopped.
static const int   kMaxToolIters = 64;
static const size_t kToolResultCap = 8 * 1024;
// Repetition guard (the real budget): the iteration cap is a last-resort backstop,
// this catches the actual runaway pattern early. Same (tool, args) repeated this
// many times → a one-shot corrective nudge; repeated this many → stop the turn.
static const int   kRepeatNudge = 3;
static const int   kRepeatStop  = 5;

// ── Display rows ──────────────────────────────────────────────────────────────

static void row_add(AgentRole role, std::string text, std::string detail = "") {
    std::lock_guard<std::mutex> lk(s_mu);
    s_rows.push_back({role, std::move(text), std::move(detail), false});
}

// Add a row and return its index so it can be updated in place (used for
// live "waiting on …" progress while the harness absorbs a poll loop).
static int row_add_idx(AgentRole role, std::string text) {
    std::lock_guard<std::mutex> lk(s_mu);
    s_rows.push_back({role, std::move(text), "", false});
    return (int)s_rows.size() - 1;
}

static void row_set_text(int idx, const std::string& text) {
    std::lock_guard<std::mutex> lk(s_mu);
    if (idx >= 0 && idx < (int)s_rows.size()) s_rows[idx].text = text;
}

static void row_stream_begin() {
    std::lock_guard<std::mutex> lk(s_mu);
    s_rows.push_back({AgentRole::Assistant, "", "", true});
}

static void row_stream_append(const std::string& delta) {
    std::lock_guard<std::mutex> lk(s_mu);
    if (!s_rows.empty() && s_rows.back().streaming) s_rows.back().text += delta;
}

static void row_stream_end() {
    std::lock_guard<std::mutex> lk(s_mu);
    if (!s_rows.empty() && s_rows.back().streaming) {
        s_rows.back().streaming = false;
        if (s_rows.back().text.empty()) s_rows.pop_back();
    }
}

// ── Tool table (generated from server.py) ─────────────────────────────────────
// Every tool is available: ipc:true tools go straight to the editor socket,
// ipc:false (python-implemented) tools go through the server.py MCP bridge.

struct ToolInfo { json decl; bool has_quiet = false; bool ipc = false; };

static const std::vector<std::pair<std::string, ToolInfo>>& tool_table() {
    static std::vector<std::pair<std::string, ToolInfo>> table = [] {
        std::vector<std::pair<std::string, ToolInfo>> t;
        json all = json::parse(AGENT_TOOLS_JSON);
        for (auto& tool : all) {
            std::string name = tool["name"].get<std::string>();
            // find_and_add_clip is retired from the in-app agent: it ran its own
            // windowed MDX-Net+whisper pass into a throwaway cache and dropped a
            // stray clip that drifted lyric offsets. The agent transcribes via
            // trigger_pipeline (which lays the lyrics) and locates phrases with
            // search_transcript — one transcription path, no divergent second one.
            if (name == "find_and_add_clip") continue;
            ToolInfo info;
            info.ipc = tool.value("ipc", false);
            info.decl = {
                {"type", "function"},
                {"function", {
                    {"name",        tool["name"]},
                    {"description", tool["description"]},
                    {"parameters",  tool["inputSchema"]},
                }},
            };
            auto& schema = tool["inputSchema"];
            info.has_quiet = schema.contains("properties") &&
                             schema["properties"].contains("quiet");
            t.push_back({name, std::move(info)});
        }
        return t;
    }();
    return table;
}

static json tools_decl_json(bool vision) {
    json arr = json::array();
    for (auto& [name, info] : tool_table()) {
        // A vision-enabled harness sees frames with its own eyes (take_snapshot /
        // get_stills / make_contact_sheet), so the local Moondream scene-captioning
        // pair is redundant — and slow (CPU ONNX, 824 MB autoregressive decoder).
        // Drop it when "send snapshot images to the model" (cfg.vision) is on.
        if (vision && (name == "describe_video" || name == "get_video_description"))
            continue;
        arr.push_back(info.decl);
    }
    return arr;
}

// ── IPC self-client ───────────────────────────────────────────────────────────
// One connection per call, single JSON-RPC line each way — same protocol the
// MCP server speaks. Served by ipc_server_poll on the main thread.

static bool ipc_request(const std::string& method, const json& params,
                        json& result, std::string& err) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { err = "socket() failed"; return false; }
    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path(), sizeof(addr.sun_path) - 1);
    if (connect(fd, (sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd); err = "cannot connect to the editor IPC socket"; return false;
    }
    json req = {{"jsonrpc", "2.0"}, {"id", "agent"},
                {"method", method}, {"params", params}};
    std::string line = req.dump();
    line += "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t n = write(fd, line.data() + off, line.size() - off);
        if (n <= 0) { close(fd); err = "IPC write failed"; return false; }
        off += (size_t)n;
    }
    std::string buf;
    char chunk[65536];
    while (buf.empty() || buf.back() != '\n') {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n <= 0) break;
        buf.append(chunk, (size_t)n);
    }
    close(fd);
    if (buf.empty()) { err = "empty IPC response"; return false; }
    json resp = json::parse(buf, nullptr, false);
    if (resp.is_discarded()) { err = "unparseable IPC response"; return false; }
    if (resp.contains("error")) {
        err = resp["error"].is_string() ? resp["error"].get<std::string>()
                                        : resp["error"].dump();
        return false;
    }
    result = resp.value("result", json::object());
    return true;
}

// ── server.py MCP bridge ──────────────────────────────────────────────────────
// Python-implemented tools (ipc:false — activity scans, contact sheets,
// transcript-search orchestration, smart clip finding, ...) are served by a
// persistent server.py child speaking MCP over stdio: newline-delimited
// JSON-RPC, the exact transport external agents use. server.py stays the
// single source of truth for those tools; the editor calls it makes loop
// back into our own IPC socket.

static struct {
    pid_t       pid     = 0;
    int         to_fd   = -1;   // child stdin (we write requests)
    int         from_fd = -1;   // child stdout (we read responses)
    int         next_id = 1;    // 0 is reserved for initialize
    std::string rbuf;           // partial-line read buffer
} s_bridge;
static std::mutex  s_bridge_mu;     // lifecycle (worker thread vs shutdown)
static std::string s_bridge_err;

static void bridge_close_locked() {
    if (s_bridge.to_fd   >= 0) close(s_bridge.to_fd);
    if (s_bridge.from_fd >= 0) close(s_bridge.from_fd);
    if (s_bridge.pid > 0) {
        kill(s_bridge.pid, SIGTERM);
        int st = 0;
        waitpid(s_bridge.pid, &st, 0);
    }
    s_bridge = {};
}

static std::string mcp_server_path() {
    if (const char* p = getenv("PMS_MCP_SERVER")) return p;
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return "";
    exe[n] = 0;
    namespace fs = std::filesystem;
    fs::path bin_dir = fs::path(exe).parent_path();
    for (const fs::path& cand : { bin_dir / ".." / "mcp_server" / "server.py",
                                  bin_dir / "mcp_server" / "server.py" }) {
        std::error_code ec;
        if (fs::exists(cand, ec)) return fs::weakly_canonical(cand, ec).string();
    }
    return "";
}

static bool bridge_write(const json& msg) {
    if (s_bridge.to_fd < 0) return false;
    std::string line = msg.dump();
    line += "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t n = write(s_bridge.to_fd, line.data() + off, line.size() - off);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

// Read one newline-terminated message. Polls in 200 ms slices so Stop can
// abort a long-running python tool instead of leaving the worker blocked.
static bool bridge_read_line(std::string& line, double timeout_sec,
                             std::string& err) {
    auto t0 = std::chrono::steady_clock::now();
    char chunk[65536];
    for (;;) {
        size_t nl = s_bridge.rbuf.find('\n');
        if (nl != std::string::npos) {
            line = s_bridge.rbuf.substr(0, nl);
            s_bridge.rbuf.erase(0, nl + 1);
            return true;
        }
        if (s_stop) { err = "stopped"; return false; }
        if (std::chrono::duration<double>(
                std::chrono::steady_clock::now() - t0).count() > timeout_sec) {
            err = "python tool bridge timed out";
            return false;
        }
        pollfd pf = { s_bridge.from_fd, POLLIN, 0 };
        int pr = poll(&pf, 1, 200);
        if (pr < 0)  { err = "bridge poll failed";  return false; }
        if (pr == 0) continue;
        ssize_t n = read(s_bridge.from_fd, chunk, sizeof(chunk));
        if (n <= 0)  { err = "python tool bridge exited"; return false; }
        s_bridge.rbuf.append(chunk, (size_t)n);
    }
}

// Send a request and wait for the response with the matching id, skipping
// notifications and any other traffic.
static bool bridge_rpc(const json& req, json& result, double timeout_sec,
                       std::string& err) {
    if (!bridge_write(req)) { err = "bridge write failed"; return false; }
    int want_id = req["id"].get<int>();
    for (;;) {
        std::string line;
        if (!bridge_read_line(line, timeout_sec, err)) return false;
        json msg = json::parse(line, nullptr, false);
        if (msg.is_discarded()) continue;
        if (!msg.contains("id") || !msg["id"].is_number() ||
            msg["id"].get<int>() != want_id) continue;
        if (msg.contains("error")) {
            err = msg["error"].is_object()
                      ? msg["error"].value("message", msg["error"].dump())
                      : msg["error"].dump();
            return false;
        }
        result = msg.value("result", json::object());
        return true;
    }
}

// Spawn server.py and run the MCP initialize handshake. Reuses a live child.
static bool bridge_ensure() {
    std::lock_guard<std::mutex> lk(s_bridge_mu);
    if (s_bridge.pid > 0) {
        int st = 0;
        if (waitpid(s_bridge.pid, &st, WNOHANG) == 0) return true;  // alive
        s_bridge.pid = 0;   // already reaped above
        bridge_close_locked();
    }
    std::string srv = mcp_server_path();
    if (srv.empty()) {
        s_bridge_err = "server.py not found next to the app "
                       "(set PMS_MCP_SERVER to its path)";
        return false;
    }

    int in_pipe[2], out_pipe[2];   // in: us → child stdin, out: child stdout → us
    if (pipe(in_pipe) != 0) { s_bridge_err = "pipe() failed"; return false; }
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        s_bridge_err = "pipe() failed";
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);  close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        s_bridge_err = "fork() failed";
        return false;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(in_pipe[0]);  close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        // stderr → log file; stray prints there can't corrupt the protocol.
        int log = open("/tmp/pms_agent_bridge.log",
                       O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (log >= 0) { dup2(log, STDERR_FILENO); close(log); }
        const char* py = getenv("PMS_MCP_PYTHON");
        if (!py) py = "python3";
        execlp(py, py, srv.c_str(), (char*)nullptr);
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    s_bridge.pid     = pid;
    s_bridge.to_fd   = in_pipe[1];
    s_bridge.from_fd = out_pipe[0];
    s_bridge.next_id = 1;
    s_bridge.rbuf.clear();

    json init = {{"jsonrpc", "2.0"}, {"id", 0}, {"method", "initialize"},
                 {"params", {{"protocolVersion", "2024-11-05"},
                             {"capabilities", json::object()},
                             {"clientInfo", {{"name", "pms-agent-harness"},
                                             {"version", "1.0"}}}}}};
    json res; std::string err;
    if (!bridge_rpc(init, res, 30.0, err)) {
        s_bridge_err = "server.py failed to initialize: " + err +
                       " (see /tmp/pms_agent_bridge.log)";
        bridge_close_locked();
        return false;
    }
    bridge_write({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    return true;
}

// ── Image helpers (vision) ────────────────────────────────────────────────────

static std::vector<unsigned char> b64_decode(const std::string& in) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<unsigned char> out;
    unsigned acc = 0; int bits = 0;
    for (char c : in) {
        int v = val(c);
        if (v < 0) continue;
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((unsigned char)((acc >> bits) & 0xFF));
        }
    }
    return out;
}

static std::string b64_encode(const unsigned char* data, size_t len) {
    static const char* tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = data[i] << 16;
        if (i + 1 < len) v |= data[i + 1] << 8;
        if (i + 2 < len) v |= data[i + 2];
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out += (i + 2 < len) ? tbl[v & 63] : '=';
    }
    return out;
}

// Load a PNG/JPG, box-downscale so the longest edge ≤ max_edge, re-encode to
// JPEG in memory (much smaller token footprint than PNG for photos), return a
// data: URL. Empty string on failure.
static std::string image_file_to_data_url(const std::string& path, int max_edge) {
    int w = 0, h = 0, ch = 0;
    unsigned char* px = stbi_load(path.c_str(), &w, &h, &ch, 3);
    if (!px || w <= 0 || h <= 0) { if (px) stbi_image_free(px); return ""; }

    int ow = w, oh = h;
    if (w > max_edge || h > max_edge) {
        float s = (float)max_edge / (float)(w > h ? w : h);
        ow = (int)(w * s); oh = (int)(h * s);
        if (ow < 1) ow = 1;
        if (oh < 1) oh = 1;
    }
    std::vector<unsigned char> small((size_t)ow * oh * 3);
    for (int y = 0; y < oh; ++y) {
        int sy0 = y * h / oh, sy1 = (y + 1) * h / oh;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < ow; ++x) {
            int sx0 = x * w / ow, sx1 = (x + 1) * w / ow;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int sy = sy0; sy < sy1; ++sy)
                for (int sx = sx0; sx < sx1; ++sx) {
                    const unsigned char* p = px + ((size_t)sy * w + sx) * 3;
                    r += p[0]; g += p[1]; b += p[2]; ++n;
                }
            unsigned char* d = small.data() + ((size_t)y * ow + x) * 3;
            d[0] = (unsigned char)(r / n);
            d[1] = (unsigned char)(g / n);
            d[2] = (unsigned char)(b / n);
        }
    }
    stbi_image_free(px);

    std::vector<unsigned char> jpg;
    stbi_write_jpg_to_func(
        [](void* ctx, void* data, int size) {
            auto* v = (std::vector<unsigned char>*)ctx;
            v->insert(v->end(), (unsigned char*)data, (unsigned char*)data + size);
        },
        &jpg, ow, oh, 3, small.data(), 90);
    if (jpg.empty()) return "";
    return "data:image/jpeg;base64," + b64_encode(jpg.data(), jpg.size());
}

// ── curl child ────────────────────────────────────────────────────────────────

struct CurlStream { FILE* out = nullptr; pid_t pid = 0; std::string hdr_path, body_path; };

static void curl_end(CurlStream& cs);

static bool curl_begin(const std::string& url, const std::string& api_key,
                       const std::string& body, CurlStream& cs) {
    char hdr_tmpl[]  = "/tmp/pms_agent_hdr_XXXXXX";
    char body_tmpl[] = "/tmp/pms_agent_body_XXXXXX";
    int hfd = mkstemp(hdr_tmpl);
    int bfd = mkstemp(body_tmpl);
    if (hfd < 0 || bfd < 0) {
        if (hfd >= 0) { close(hfd); unlink(hdr_tmpl); }
        if (bfd >= 0) { close(bfd); unlink(body_tmpl); }
        return false;
    }
    fchmod(hfd, 0600); fchmod(bfd, 0600);
    // The Authorization header goes through a 0600 config file, never argv —
    // argv is world-readable in /proc while curl runs.
    std::string hdr = "header = \"Authorization: Bearer " + api_key + "\"\n";
    if (write(hfd, hdr.data(), hdr.size()) != (ssize_t)hdr.size()) { /* fallthrough */ }
    if (write(bfd, body.data(), body.size()) != (ssize_t)body.size()) { /* fallthrough */ }
    close(hfd); close(bfd);
    cs.hdr_path = hdr_tmpl; cs.body_path = body_tmpl;

    // From here on, failure paths go through curl_end so the 0600 header
    // file holding the Bearer key never outlives the attempt.
    int pipefd[2];
    if (pipe(pipefd) != 0) { curl_end(cs); return false; }
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]); close(pipefd[1]);
        curl_end(cs); return false;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]); close(pipefd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        std::string data_arg = "@" + cs.body_path;
        execlp("curl", "curl", "-sN", "--no-buffer",
               "--max-time", "600",
               "--config", cs.hdr_path.c_str(),
               "-H", "Content-Type: application/json",
               "--data-binary", data_arg.c_str(),
               url.c_str(), (char*)nullptr);
        _exit(127);
    }
    close(pipefd[1]);
    cs.pid = pid;
    cs.out = fdopen(pipefd[0], "r");
    if (!cs.out) {
        close(pipefd[0]);
        kill(pid, SIGTERM);
        curl_end(cs);  // reaps the child, unlinks the temp files
        return false;
    }
    s_curl_pid = pid;
    return true;
}

static void curl_end(CurlStream& cs) {
    if (cs.out) fclose(cs.out);
    if (cs.pid > 0) { int st = 0; waitpid(cs.pid, &st, 0); }
    s_curl_pid = 0;
    if (!cs.hdr_path.empty())  unlink(cs.hdr_path.c_str());
    if (!cs.body_path.empty()) unlink(cs.body_path.c_str());
    cs = {};
}

// ── Secret Service (secret-tool) ──────────────────────────────────────────────

static int run_cmd_status(const std::string& cmd) {
    int rc = pms_system(cmd.c_str());
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}

bool agent_key_available() {
    static int avail = -1;
    if (avail < 0)
        avail = run_cmd_status("command -v secret-tool >/dev/null 2>&1") == 0 ? 1 : 0;
    return avail == 1;
}

static std::string key_lookup() {
    // Test-only override so end-to-end runs don't need the user's keyring.
    if (const char* k = getenv("PMS_AGENT_KEY")) return k;
    FILE* p = popen("secret-tool lookup service pms-agent key api 2>/dev/null", "r");
    if (!p) return "";
    std::string out;
    char buf[512];
    while (fgets(buf, sizeof(buf), p)) out += buf;
    pclose(p);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

bool agent_key_present() {
    // PMS_AGENT_KEY counts: otherwise the settings UI claims "no key" while
    // the agent works fine off the env override.
    if (const char* k = getenv("PMS_AGENT_KEY")) return *k != '\0';
    return agent_key_available() && !key_lookup().empty();
}

bool agent_key_store(const std::string& key) {
    if (!agent_key_available() || key.empty()) return false;
    FILE* p = popen("secret-tool store --label 'Pop Maker Studio Agent' "
                    "service pms-agent key api 2>/dev/null", "w");
    if (!p) return false;
    fwrite(key.data(), 1, key.size(), p);
    return pclose(p) == 0;
}

bool agent_key_clear() {
    if (!agent_key_available()) return false;
    return run_cmd_status("secret-tool clear service pms-agent key api 2>/dev/null") == 0;
}

// ── Tool execution ────────────────────────────────────────────────────────────

static std::string truncate_result(std::string s) {
    if (s.size() <= kToolResultCap) return s;
    // Back up to a UTF-8 sequence boundary — a string cut mid-sequence is
    // invalid UTF-8 and json::dump() throws on it next request.
    size_t cut = kToolResultCap;
    while (cut > 0 && (s[cut] & 0xC0) == 0x80) --cut;
    s.resize(cut);
    s += "\n…[truncated — re-query with a slimmer tool if you need more]";
    return s;
}

// Execute an ipc:false tool through the server.py bridge. MCP text parts are
// concatenated; image parts (contact sheets, stills) are written to temp
// files and attached to the wire for vision models, same as take_snapshot.
static std::string bridge_tool_exec(const std::string& name, const json& args,
                                    std::vector<json>& extra_wire_msgs,
                                    bool vision) {
    if (!bridge_ensure())
        return "error: python tool bridge unavailable — " + s_bridge_err;

    json req = {{"jsonrpc", "2.0"}, {"id", s_bridge.next_id++},
                {"method", "tools/call"},
                {"params", {{"name", name}, {"arguments", args}}}};
    json res; std::string err;
    // Generous deadline: some python tools legitimately run for minutes
    // (windowed transcript search, activity scans). Stop aborts early.
    if (!bridge_rpc(req, res, 600.0, err)) {
        std::lock_guard<std::mutex> lk(s_bridge_mu);
        bridge_close_locked();   // crashed / hung / stopped — respawn next call
        return "error: " + err;
    }

    bool is_err = res.value("isError", false);
    std::string text;
    for (auto& part : res.value("content", json::array())) {
        std::string type = part.value("type", "");
        if (type == "text") {
            if (!text.empty()) text += "\n";
            text += part.value("text", "");
        } else if (type == "image") {
            std::vector<unsigned char> bytes =
                b64_decode(part.value("data", ""));
            char tmpl[] = "/tmp/pms_agent_img_XXXXXX";
            int fd = bytes.empty() ? -1 : mkstemp(tmpl);
            if (fd >= 0) {
                bool ok = write(fd, bytes.data(), bytes.size()) ==
                          (ssize_t)bytes.size();
                close(fd);
                if (ok) {
                    if (!text.empty()) text += "\n";
                    if (vision) {
                        std::string url = image_file_to_data_url(tmpl, 1024);
                        if (!url.empty()) {
                            row_add(AgentRole::Image, tmpl);
                            extra_wire_msgs.push_back({
                                {"role", "user"},
                                {"content", json::array({
                                    {{"type", "text"},
                                     {"text", "[tool output image: " + name + "]"}},
                                    {{"type", "image_url"},
                                     {"image_url", {{"url", url}}}},
                                })},
                            });
                            text += "(image attached)";
                        } else {
                            text += "[image output saved to " +
                                    std::string(tmpl) + "]";
                        }
                    } else {
                        text += "[image output saved to " + std::string(tmpl) +
                                " — enable vision in settings to see it]";
                    }
                }
            }
        }
    }
    if (is_err && text.rfind("error", 0) != 0) text = "error: " + text;
    return truncate_result(text);
}

// ── Poll absorption ───────────────────────────────────────────────────────────
// The get_*_status tools are designed around agents that poll once per model
// round — but every poll costs a full model round-trip, so a long operation
// (a 40-scene describe_video is minutes of 'running') exhausts the tool
// budget doing nothing. The harness absorbs the loop instead: one status
// call from the model blocks here, re-polling every few seconds with a live
// progress row in the panel, and returns the terminal result.

static bool poll_tool_in_progress(const std::string& name, const json& r) {
    auto sval = [&](const char* k) -> std::string {
        return (r.contains(k) && r[k].is_string()) ? r[k].get<std::string>() : "";
    };
    if (name == "get_export_status")       return r.value("running", false);
    if (name == "get_search_status")       return r.value("running", false);
    if (name == "get_pipeline_status") {
        std::string st = sval("stage");
        return st == "extract" || st == "transcribe" || st == "align";
    }
    if (name == "get_activity_status")     return sval("state") == "running";
    if (name == "get_video_description" || name == "get_audio_analysis")
        return sval("status") == "running";
    if (name == "get_bg_remove_status") {
        std::string st = sval("status");
        return st == "processing" || st == "waiting_for_proxy";
    }
    return false;  // not a poll tool
}

// result_str holds the first response; refetch() re-issues the same call.
// Returns the terminal response (or the last one on stop/timeout).
template <typename Refetch>
static std::string absorb_polls(const std::string& name, std::string result_str,
                                Refetch refetch) {
    json r = json::parse(result_str, nullptr, false);
    if (r.is_discarded() || !poll_tool_in_progress(name, r)) return result_str;

    auto t0 = std::chrono::steady_clock::now();
    int wrow = row_add_idx(AgentRole::Info, "Waiting for: " + action_words(name));
    const double kPollCapSec = 900.0;   // 15 min, then hand back to the model
    while (!s_stop) {
        double el = std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - t0).count();
        if (el > kPollCapSec) {
            row_set_text(wrow, "\xe2\x8f\xb3 " + name +
                         " still running after 15 min \xe2\x80\x94 handing back");
            return result_str;
        }
        usleep(2500 * 1000);
        if (s_stop) break;
        result_str = refetch();
        char buf[160];
        snprintf(buf, sizeof(buf), "\xe2\x8f\xb3 waiting on %s\xe2\x80\xa6 %ds",
                 name.c_str(), (int)el);
        row_set_text(wrow, buf);
        r = json::parse(result_str, nullptr, false);
        if (r.is_discarded() || !poll_tool_in_progress(name, r)) {
            snprintf(buf, sizeof(buf), "\xe2\x8f\xb3 %s finished after %ds",
                     name.c_str(), (int)el);
            row_set_text(wrow, buf);
            return result_str;
        }
    }
    row_set_text(wrow, "\xe2\x8f\xb3 " + name + " wait stopped");
    return result_str;
}

// Returns tool-role content (a text string, for API compatibility).
// extra_wire_msgs: appended AFTER the tool_result — used for snapshot images
// that must trail the tool_call_id response to keep the wire legal everywhere.
static std::string exec_tool(const std::string& name, json args,
                             std::vector<json>& extra_wire_msgs, bool vision) {
    // Default to small acks — the model can re-read state explicitly.
    const ToolInfo* info = nullptr;
    for (auto& [n, i] : tool_table()) if (n == name) { info = &i; break; }
    if (!info) return "error: unknown tool '" + name + "'";
    if (info->has_quiet && !args.contains("quiet")) args["quiet"] = true;

    // Python-implemented tools route through the server.py MCP bridge.
    if (!info->ipc)
        return absorb_polls(name,
                            bridge_tool_exec(name, args, extra_wire_msgs, vision),
                            [&] {
                                return bridge_tool_exec(name, args,
                                                        extra_wire_msgs, vision);
                            });

    json result; std::string err;
    // Default to the render source — canvas grabs the preview rect at display
    // size, which can be tiny (e.g. 175x312) when panels are open, making
    // text illegible for the model. An explicit source is honored: render
    // snapshots fail on text-only projects with a hint to use canvas.
    if (name == "take_snapshot" && !args.contains("source"))
        args["source"] = "render";
    if (!ipc_request(name, args, result, err))
        return "error: " + err;

    // take_snapshot is async: poll status, attach image as trailing user msg.
    if (name == "take_snapshot") {
        for (int i = 0; i < 50 && !s_stop; ++i) {
            usleep(200 * 1000);
            json st; std::string serr;
            if (!ipc_request("get_snapshot_status", json::object(), st, serr))
                return "error: " + serr;
            if (st.value("done", false)) {
                if (st.contains("error"))
                    return "error: " + st["error"].get<std::string>();
                std::string path = st.value("path", "");
                std::string note = "snapshot saved to " + path;
                if (vision && !path.empty()) {
                    std::string url = image_file_to_data_url(path, 1024);
                    if (!url.empty()) {
                        row_add(AgentRole::Image, path);
                        extra_wire_msgs.push_back({
                            {"role", "user"},
                            {"content", json::array({
                                {{"type", "text"},
                                 {"text", "[tool output image: take_snapshot]"}},
                                {{"type", "image_url"},
                                 {"image_url", {{"url", url}}}},
                            })},
                        });
                    }
                }
                return note;
            }
        }
        return "error: snapshot timed out";
    }
    return absorb_polls(name, truncate_result(result.dump()), [&] {
        json r2; std::string e2;
        if (!ipc_request(name, args, r2, e2)) return "error: " + e2;
        return truncate_result(r2.dump());
    });
}

// Keep only the newest snapshot image on the wire. Each image part is
// ~100-200 KB of base64 re-sent with every request, and a stale frame of the
// canvas misleads the model more than it helps. Caller holds s_mu.
static void prune_stale_images_locked() {
    int newest = -1;
    for (int i = (int)s_wire.size() - 1; i >= 0 && newest < 0; --i)
        if (s_wire[i]["content"].is_array())
            for (auto& part : s_wire[i]["content"])
                if (part.value("type", "") == "image_url") { newest = i; break; }
    for (int i = 0; i < newest; ++i) {
        if (!s_wire[i]["content"].is_array()) continue;
        for (auto& part : s_wire[i]["content"])
            if (part.value("type", "") == "image_url")
                part = {{"type", "text"},
                        {"text", "[stale snapshot omitted — take_snapshot "
                                 "again for the current canvas]"}};
    }
}

// ── The chat loop ─────────────────────────────────────────────────────────────

static const char* kSystemPrompt =
    "You are the embedded editing agent inside Pop Maker Studio, a desktop "
    "video editor. You edit the project the user currently has open by "
    "calling tools; the user watches the canvas and timeline update live. "
    "LAYERING: Track 0 is the TOP layer and composites OVER the tracks below "
    "it; an FX/adjustment/background brick affects everything below it on the "
    "timeline. get_project returns an ASCII 'timeline' map — read it to see "
    "track order, clip timing, and where clips overlap. Lyrics/subtitle and "
    "generated-FX tracks are 'managed': change them with set_typography_preset, "
    "not by editing their clips. Times are in seconds. Mutations return small "
    "acks; call get_project or get_clips when you need to read state. You can "
    "put videos and images on the timeline. Never call new_project to recover "
    "from confusion — it wipes the user's work; make targeted edits or undo.\n"
    "PERCEPTION: to understand video content, use describe_video + "
    "get_video_description — local scene captions as text, they work even "
    "without vision. For spoken content use get_transcript / "
    "search_transcript. For screen recordings use detect_screen_activity + "
    "get_activity_status. take_snapshot shows the canvas composition; it "
    "only helps if you are a vision model, and it is the wrong tool for "
    "reading video content — do not scrub the playhead taking snapshots.\n"
    "ASYNC OPS: after starting one (describe_video, trigger_pipeline, "
    "trigger_export, detect_screen_activity, ...) call its get_*_status tool "
    "ONCE — it blocks internally until the operation finishes and returns "
    "the final result. Never poll in a loop.\n"
    "LYRICS (trigger_pipeline lays them — like the UI's Generate Lyrics button): "
    "when the audio is a clip on the timeline, trigger_pipeline lays the styled "
    "lyric bricks itself the moment it finishes, positioned to the brick — you do "
    "NOT call set_typography_preset to place them. Flow: (1) put the song on the "
    "timeline (add_track + add_clip type='audio'); (2) if you only want a SECTION, "
    "trim the audio brick to it FIRST; (3) trigger_pipeline(preset='flash'|'apple'|"
    "'spotify'|...) ONCE — it separates vocals first (clean voices on any source); "
    "(4) call get_pipeline_status once "
    "to wait for stage='done'. Lyric timings are placed relative to the brick, so "
    "if you move or trim the brick AFTER transcribing, re-run set_typography_preset "
    "to re-fit them (that is also how you swap presets). NEVER run a second "
    "transcription to 'locate' a section — use search_transcript on the existing "
    "transcript. One transcription per audio: if one is running or done, read "
    "get_transcript / get_pipeline_status instead of starting another.\n"
    "MAKE A SECTION: to cut an existing full project down to one part, delete the "
    "off-section clips, then call make_section(start, end) ONCE — it trims the audio "
    "to the window, shifts everything to t=0, and keeps every track in sync. NEVER "
    "leave the audio full-length with the kept clips floating in the middle of the "
    "timeline; deleting clips is only half the job.\n"
    "PROBE BEFORE ASKING: when the user provides media, gather facts with tools "
    "before asking them anything — get_media_info for resolution/duration/codec, "
    "describe_video + get_video_description for visual content, get_transcript / "
    "search_transcript for spoken content, trigger_pipeline for lyrics (for a "
    "SECTION, trim the brick first — see LYRICS; never transcribe the whole song "
    "when only a part is wanted). Only ask "
    "the user about subjective choices (style, pacing, colors) that tools cannot "
    "determine.\n"
    "Be concise in prose — do the work with tools and summarize briefly.";

static void worker_turn() {
    std::string api_key = key_lookup();
    if (api_key.empty()) {
        row_add(AgentRole::Error,
                "The agent is not connected. Add your key in Settings, under Agent.");
        s_running = false;
        return;
    }

    AgentConfig cfg;
    { std::lock_guard<std::mutex> lk(s_mu); cfg = s_cfg; }
    std::string url = cfg.base_url;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/chat/completions";

    // Per-turn (not static): the toolset depends on cfg.vision, which the user
    // can toggle in settings between turns.
    json tools_decl = tools_decl_json(cfg.vision);

    // Repetition tracking for this turn: a call only counts as "no progress" when
    // the SAME (tool|args) returns the SAME result — so legitimately repeated calls
    // that advance a workflow (e.g. get_video_description{} per clip, each a
    // different description) never trip it. rep_last holds the last result hash.
    std::unordered_map<std::string, int>    rep_counts;
    std::unordered_map<std::string, size_t> rep_last;
    std::set<std::string> rep_nudged;

    for (int iter = 0; iter < kMaxToolIters && !s_stop; ++iter) {
        json body;
        {
            std::lock_guard<std::mutex> lk(s_mu);
            prune_stale_images_locked();
            body = {{"model", cfg.model}, {"messages", s_wire},
                    {"tools", tools_decl}, {"stream", true}};
        }

        CurlStream cs;
        if (!curl_begin(url, api_key, body.dump(), cs)) {
            row_add(AgentRole::Error, "The agent could not be reached. Are you online?");
            break;
        }

        // ── SSE stream: accumulate content + tool_call deltas ────────────────
        std::string content;
        std::string finish;
        json calls = json::array();   // accumulated by index
        std::string err_body;         // non-SSE error response
        bool stream_started = false;
        char* lineptr = nullptr; size_t cap = 0; ssize_t n;
        while ((n = getline(&lineptr, &cap, cs.out)) > 0) {
            if (s_stop) { kill(cs.pid, SIGTERM); break; }
            std::string line(lineptr, (size_t)n);
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
                line.pop_back();
            if (line.empty()) continue;
            if (line.rfind("data:", 0) != 0) { err_body += line; continue; }
            std::string payload = line.substr(5);
            if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
            if (payload == "[DONE]") break;
            json ev = json::parse(payload, nullptr, false);
            if (ev.is_discarded() || !ev.contains("choices") ||
                ev["choices"].empty()) continue;
            auto& choice = ev["choices"][0];
            if (choice.contains("finish_reason") &&
                !choice["finish_reason"].is_null())
                finish = choice["finish_reason"].get<std::string>();
            if (!choice.contains("delta")) continue;
            auto& delta = choice["delta"];
            if (delta.contains("content") && delta["content"].is_string()) {
                std::string piece = delta["content"].get<std::string>();
                if (!piece.empty()) {
                    if (!stream_started) { row_stream_begin(); stream_started = true; }
                    content += piece;
                    row_stream_append(piece);
                }
            }
            if (delta.contains("tool_calls")) {
                for (auto& tc : delta["tool_calls"]) {
                    size_t idx = tc.value("index", 0);
                    while (calls.size() <= idx)
                        calls.push_back({{"id", ""},
                                         {"type", "function"},
                                         {"function", {{"name", ""},
                                                       {"arguments", ""}}}});
                    auto& slot = calls[idx];
                    if (tc.contains("id") && tc["id"].is_string())
                        slot["id"] = tc["id"];
                    if (tc.contains("function")) {
                        auto& f = tc["function"];
                        if (f.contains("name") && f["name"].is_string())
                            slot["function"]["name"] =
                                slot["function"]["name"].get<std::string>() +
                                f["name"].get<std::string>();
                        if (f.contains("arguments") && f["arguments"].is_string())
                            slot["function"]["arguments"] =
                                slot["function"]["arguments"].get<std::string>() +
                                f["arguments"].get<std::string>();
                    }
                }
            }
        }
        free(lineptr);
        curl_end(cs);
        if (stream_started) row_stream_end();
        if (s_stop) break;

        if (!err_body.empty() && content.empty() && calls.empty()) {
            // Probably an HTTP error JSON ({"error": {...}})
            row_add(AgentRole::Error, "The agent service answered with an error. Click to read it.", err_body.substr(0, 2000));
            break;
        }

        // ── Append assistant message to the wire ──────────────────────────────
        json amsg = {{"role", "assistant"}};
        amsg["content"] = content.empty() ? json(nullptr) : json(content);
        if (!calls.empty()) amsg["tool_calls"] = calls;
        {
            std::lock_guard<std::mutex> lk(s_mu);
            s_wire.push_back(amsg);
        }

        if (calls.empty()) break;

        // ── Execute tool calls serially ───────────────────────────────────────
        size_t answered = 0;
        std::string nudge_tool, kill_tool;   // repetition verdicts for this round
        for (auto& call : calls) {
            if (s_stop) break;
            std::string tname = call["function"]["name"].get<std::string>();
            std::string targs_s = call["function"]["arguments"].get<std::string>();
            json targs = json::parse(targs_s.empty() ? "{}" : targs_s,
                                     nullptr, false);
            std::vector<json> extra;
            std::string result = targs.is_discarded()
                ? "error: tool arguments were not valid JSON"
                : exec_tool(tname, targs, extra, cfg.vision);
            bool failed = result.rfind("error:", 0) == 0;
            row_add(failed ? AgentRole::Error : AgentRole::Tool,
                    action_words(tname) + (failed ? ": did not work" : ""),
                    "Asked: " + targs_s + "\nAnswer: " + result);
            std::lock_guard<std::mutex> lk(s_mu);
            s_wire.push_back({{"role", "tool"},
                              {"tool_call_id", call["id"]},
                              {"content", result}});
            for (auto& m : extra) s_wire.push_back(m);
            ++answered;

            // Repetition guard: same tool + identical args returning the SAME
            // result, over and over, is the real runaway/flail pattern (and the
            // bail-to-new_project loop). A changed result = progress → reset, so
            // valid repeated calls (polling, per-item status) don't trip it. Nudge
            // once, then stop — far earlier than the 64-iteration backstop.
            std::string sig = tname + "\x1f" + targs_s;
            size_t rh = std::hash<std::string>{}(result);
            auto rit = rep_last.find(sig);
            if (rit != rep_last.end() && rit->second == rh) {
                int rep = ++rep_counts[sig];
                if (rep >= kRepeatStop) kill_tool = tname;
                else if (rep >= kRepeatNudge && !rep_nudged.count(sig)) {
                    rep_nudged.insert(sig);
                    nudge_tool = tname;
                }
            } else {
                rep_last[sig]   = rh;     // new/changed result → progress made
                rep_counts[sig] = 1;
                rep_nudged.erase(sig);
            }
        }
        // Every tool_call_id must get a tool message or the API rejects the
        // whole history next turn. Synthesize results for calls skipped by
        // Stop so the conversation stays usable.
        if (answered < calls.size()) {
            std::lock_guard<std::mutex> lk(s_mu);
            for (size_t i = answered; i < calls.size(); ++i)
                s_wire.push_back({{"role", "tool"},
                                  {"tool_call_id", calls[i]["id"]},
                                  {"content", "(cancelled by user before execution)"}});
        }
        // Repetition verdicts (after the wire is consistent for this round).
        if (!kill_tool.empty()) {
            row_add(AgentRole::Error,
                    "Stopped: the agent kept repeating \"" + action_words(kill_tool) +
                    "\" without getting further. Try to say it differently.");
            break;
        }
        if (!nudge_tool.empty()) {
            std::lock_guard<std::mutex> lk(s_mu);
            s_wire.push_back({{"role", "user"},
                {"content", "[editor] You've called '" + nudge_tool +
                 "' with identical arguments several times with no progress. Stop "
                 "repeating it — use a different tool, or tell me what's blocking you. "
                 "Read the get_project 'timeline' map if you've lost track of state."}});
        }

        if (iter == kMaxToolIters - 1)
            row_add(AgentRole::Error,
                    "The agent paused after many steps. Send \"continue\" to let it go on.");
    }

    if (s_stop) row_add(AgentRole::Info, "Stopped");
    s_running = false;
}

// ── Config persistence ────────────────────────────────────────────────────────
// base_url/model/vision live in ~/.config/pop-maker-studio/agent.json so settings
// survive a restart (previously they were in-memory only — nothing reloaded them,
// so every launch reverted to the deepseek-chat default). The API key is NOT here;
// it stays in the system keyring.

static std::string agent_config_path() {
    const char* xdg  = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    std::string base = (xdg && *xdg) ? std::string(xdg)
                     : home          ? std::string(home) + "/.config"
                                     : std::string("/tmp");
    std::string dir = base + "/pop-maker-studio";
    std::error_code ec; std::filesystem::create_directories(dir, ec);
    return dir + "/agent.json";
}

static void save_config_locked() {   // caller holds s_mu
    json j = {{"base_url", s_cfg.base_url}, {"model", s_cfg.model},
              {"vision", s_cfg.vision}};
    std::ofstream f(agent_config_path());
    if (f) f << j.dump(2);
}

static void ensure_config_loaded() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::lock_guard<std::mutex> lk(s_mu);
        std::ifstream f(agent_config_path());
        if (f) {
            json j = json::parse(f, nullptr, false);
            if (!j.is_discarded()) {
                if (j.value("base_url", std::string()) != "") s_cfg.base_url = j["base_url"];
                if (j.value("model",    std::string()) != "") s_cfg.model    = j["model"];
                if (j.contains("vision") && j["vision"].is_boolean())
                    s_cfg.vision = j["vision"].get<bool>();
            }
        }
        // Env overrides always win (dev/test) — re-apply on top of the file.
        if (const char* u = getenv("PMS_AGENT_BASE_URL")) s_cfg.base_url = u;
        if (const char* m = getenv("PMS_AGENT_MODEL"))    s_cfg.model    = m;
    });
}

// ── Connection test (Settings → Apply & Test) ─────────────────────────────────
// One non-streaming, one-token request to (base_url, model, key) to confirm the
// whole chain before a real turn — catches a bad model id, a 401, or a wrong URL
// instead of failing silently mid-conversation.

// Blocking POST: key via a 0600 --config file (never argv), body via a temp file,
// HTTP status appended by curl's -w. fork/exec (no shell) so a user-set URL can't
// inject. `out` ends with "\n<http_code>".
static bool curl_post_blocking(const std::string& url, const std::string& key,
                               const std::string& body, std::string& out) {
    char hdr_tmpl[]  = "/tmp/pms_test_hdr_XXXXXX";
    char body_tmpl[] = "/tmp/pms_test_body_XXXXXX";
    int hfd = mkstemp(hdr_tmpl), bfd = mkstemp(body_tmpl);
    if (hfd < 0 || bfd < 0) {
        if (hfd >= 0) { close(hfd); unlink(hdr_tmpl); }
        if (bfd >= 0) { close(bfd); unlink(body_tmpl); }
        return false;
    }
    fchmod(hfd, 0600); fchmod(bfd, 0600);
    std::string hdr = "header = \"Authorization: Bearer " + key + "\"\n";
    if (write(hfd, hdr.data(),  hdr.size())  < 0) { /* best effort */ }
    if (write(bfd, body.data(), body.size()) < 0) { /* best effort */ }
    close(hfd); close(bfd);

    int pipefd[2];
    if (pipe(pipefd) != 0) { unlink(hdr_tmpl); unlink(body_tmpl); return false; }
    pid_t pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]);
                   unlink(hdr_tmpl); unlink(body_tmpl); return false; }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]); close(pipefd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        std::string data_arg = "@" + std::string(body_tmpl);
        execlp("curl", "curl", "-sS", "-m", "20", "-w", "\n%{http_code}",
               "--config", hdr_tmpl, "-H", "Content-Type: application/json",
               "--data-binary", data_arg.c_str(), url.c_str(), (char*)nullptr);
        _exit(127);
    }
    close(pipefd[1]);
    char buf[4096]; ssize_t n;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)n);
    close(pipefd[0]);
    int st = 0; waitpid(pid, &st, 0);
    unlink(hdr_tmpl); unlink(body_tmpl);
    return true;
}

static void test_worker(AgentConfig cfg) {
    auto finish = [](int state, const std::string& msg) {
        std::lock_guard<std::mutex> lk(s_test_mu);
        s_test_msg = msg; s_test_state = state;
    };
    std::string key = key_lookup();
    if (key.empty()) { finish(3, "No API key \xe2\x80\x94 add one below, then test."); return; }

    std::string url = cfg.base_url;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/chat/completions";
    json body = {{"model", cfg.model},
                 {"messages", json::array({{{"role","user"},{"content","ping"}}})},
                 {"max_tokens", 1}, {"stream", false}};

    std::string resp;
    if (!curl_post_blocking(url, key, body.dump(), resp) || resp.empty()) {
        finish(3, "Couldn't reach " + url); return;
    }
    size_t nl = resp.find_last_of('\n');
    int  http = (nl != std::string::npos) ? atoi(resp.c_str() + nl + 1) : 0;
    std::string bodytext = (nl != std::string::npos) ? resp.substr(0, nl) : resp;
    json j = json::parse(bodytext, nullptr, false);

    if (http == 200 && !j.is_discarded() && j.contains("choices")) {
        finish(2, cfg.model + " responded");
        return;
    }
    std::string emsg;
    if (!j.is_discarded() && j.contains("error"))
        emsg = j["error"].is_object() ? j["error"].value("message", j["error"].dump())
                                      : j["error"].dump();
    else
        emsg = bodytext.substr(0, 200);
    if (emsg.empty()) emsg = "HTTP " + std::to_string(http);
    finish(3, emsg);
}

void agent_test_begin(const AgentConfig& cfg) {
    int idle = 0;
    if (!s_test_state.compare_exchange_strong(idle, 1)) return;  // already running
    { std::lock_guard<std::mutex> lk(s_test_mu); s_test_msg = "testing\xe2\x80\xa6"; }
    if (s_test_thread.joinable()) s_test_thread.join();
    s_test_thread = std::thread(test_worker, cfg);
}

int agent_test_state(std::string& out) {
    std::lock_guard<std::mutex> lk(s_test_mu);
    out = s_test_msg;
    return s_test_state.load();
}

// ── Public API ────────────────────────────────────────────────────────────────

void agent_send(const std::string& user_text) {
    ensure_config_loaded();
    if (s_running || user_text.empty()) return;
    {
        std::lock_guard<std::mutex> lk(s_mu);
        if (s_wire.empty()) {
            // Keep the category index consistent with the filtered tool table.
            // find_and_add_clip is always dropped from the in-app agent; the
            // describe_video / get_video_description pair is dropped when vision
            // is on (see tools_decl_json).
            std::string index = AGENT_TOOLS_INDEX;
            auto drop_tool = [&](const std::string& name) {
                std::string pat = name + ", ";
                size_t fp = index.find(pat);
                if (fp != std::string::npos) index.erase(fp, pat.size());
            };
            drop_tool("find_and_add_clip");
            if (s_cfg.vision) { drop_tool("describe_video"); drop_tool("get_video_description"); }
            std::string sys = std::string(kSystemPrompt) + "\n\n" + index;
            if (s_cfg.vision)
                sys += "\n\nVISION: you can see images — use your own eyes before "
                       "asking the user. Call take_snapshot (source='ui' for the "
                       "timeline/panels, 'canvas' for the composition) to look at the "
                       "project yourself and verify your edits visually before asking. "
                       "describe_video / get_video_description are OFF for you — to read "
                       "a source video's CONTENT, pull frames you can see directly with "
                       "make_contact_sheet or get_stills; don't scrub the playhead.";
            s_wire.push_back({{"role", "system"}, {"content", sys}});
        }
        s_wire.push_back({{"role", "user"}, {"content", user_text}});
        s_rows.push_back({AgentRole::User, user_text, "", false});
    }
    s_stop    = false;
    s_running = true;
    if (s_worker.joinable()) s_worker.join();
    s_worker = std::thread(worker_turn);
}

bool agent_running() { return s_running; }

void agent_stop() {
    if (!s_running) return;
    s_stop = true;
    pid_t pid = s_curl_pid;
    if (pid > 0) kill(pid, SIGTERM);
}

std::vector<AgentRow> agent_rows_snapshot() {
    std::lock_guard<std::mutex> lk(s_mu);
    return s_rows;
}

void agent_clear() {
    if (s_running) return;
    std::lock_guard<std::mutex> lk(s_mu);
    s_rows.clear();
    s_wire = json::array();
}

void agent_shutdown() {
    agent_stop();
    if (s_worker.joinable())      s_worker.join();
    if (s_test_thread.joinable()) s_test_thread.join();
    std::lock_guard<std::mutex> lk(s_bridge_mu);
    bridge_close_locked();
}

AgentConfig agent_get_config() {
    ensure_config_loaded();
    std::lock_guard<std::mutex> lk(s_mu);
    return s_cfg;
}

void agent_set_config(const AgentConfig& cfg) {
    std::lock_guard<std::mutex> lk(s_mu);
    s_cfg = cfg;
    save_config_locked();   // persist so it survives the next launch
}
