#include "filepicker.h"
#include <cstdio>
#include <sys/wait.h>
#include <cstring>
#include <string>

// Linux: try zenity, then kdialog, then fall back to a stdin prompt.
// macOS: use osascript.
// Windows: use Win32 COMDLG (separate impl, not needed for Linux build tonight).

// Runs a dialog command: its first line of output, "" when nothing was chosen.
static std::string run_dialog(const std::string& cmd, int* exit_code) {
    *exit_code = -1;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return "";
    char buf[4096] = {};
    if (!fgets(buf, sizeof(buf), p)) buf[0] = '\0';
    const int st = pclose(p);
    *exit_code = st >= 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    std::string out(buf);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return *exit_code == 0 ? out : "";
}

// Names come from projects and looks, which other people can write.
static std::string shell_quoted(const std::string& s) {
    std::string q = "'";
    for (char c : s) if (c == '\'') q += "'\\''"; else q += c;
    return q + "'";
}

std::string filepicker_folder(const char* title) {
    int code = 0;
#if defined(__APPLE__)
    return run_dialog(std::string("osascript -e 'POSIX path of (choose folder with prompt \"") + title + "\")' 2>/dev/null", &code);
#else
    std::string dir = run_dialog("zenity --file-selection --directory --title=" + shell_quoted(title) + " 2>/dev/null", &code);
    if (!dir.empty() || code == 1 || code == 5) return dir;    // chosen or cancelled
    return run_dialog("kdialog --getexistingdirectory . --title " + shell_quoted(title) + " 2>/dev/null", &code);
#endif
}

std::string filepicker_open(const char* title,
                             const char* filter_name,
                             const char* filter_patterns)
{
#if defined(__APPLE__)
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
        "osascript -e 'POSIX path of (choose file with prompt \"%s\")' 2>/dev/null",
        title);
    FILE* p = popen(cmd, "r");
    if (!p) return "";
    char buf[4096] = {};
    fgets(buf, sizeof(buf), p);
    pclose(p);
    std::string result(buf);
    while (!result.empty() && (result.back() == '\n' || result.back() == '\r'))
        result.pop_back();
    return result;

#elif defined(_WIN32)
    // TODO: Win32 COMDLG implementation
    (void)title; (void)filter_name; (void)filter_patterns;
    return "";

#else
    // Linux — try zenity first, then kdialog
    char cmd[2048];

    // Build zenity filter string: "Audio & Video | *.wav *.mp3 *.mp4"
    snprintf(cmd, sizeof(cmd),
        "zenity --file-selection --title='%s' "
        "--file-filter='%s | %s' 2>/dev/null",
        title, filter_name, filter_patterns);
    FILE* p = popen(cmd, "r");
    if (p) {
        char buf[4096] = {};
        fgets(buf, sizeof(buf), p);
        int st = pclose(p);
        int code = (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
        if (code == 0 && buf[0] != '\0') {
            std::string result(buf);
            while (!result.empty() &&
                   (result.back() == '\n' || result.back() == '\r'))
                result.pop_back();
            if (!result.empty()) return result;
        }
        // zenity ran and the user CANCELLED (1) or it timed out (5) — done.
        // Falling through here opened a second (kdialog) dialog on cancel.
        if (code == 1 || code == 5) return "";
    }

    // Fallback: kdialog (zenity missing / failed to launch)
    snprintf(cmd, sizeof(cmd),
        "kdialog --getopenfilename . '%s' --title '%s' 2>/dev/null",
        filter_patterns, title);
    p = popen(cmd, "r");
    if (p) {
        char buf[4096] = {};
        fgets(buf, sizeof(buf), p);
        int ret = pclose(p);
        if (ret == 0 && buf[0] != '\0') {
            std::string result(buf);
            while (!result.empty() &&
                   (result.back() == '\n' || result.back() == '\r'))
                result.pop_back();
            if (!result.empty()) return result;
        }
    }

    return "";
#endif
}

std::string filepicker_save(const char* title,
                             const char* filter_name,
                             const char* filter_patterns,
                             const char* default_path)
{
#if defined(__APPLE__)
    (void)default_path;
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
        "osascript -e 'POSIX path of (choose file name with prompt \"%s\")' 2>/dev/null",
        title);
    FILE* p = popen(cmd, "r");
    if (!p) return "";
    char buf[4096] = {};
    fgets(buf, sizeof(buf), p);
    pclose(p);
    std::string result(buf);
    while (!result.empty() && (result.back() == '\n' || result.back() == '\r'))
        result.pop_back();
    return result;

#elif defined(_WIN32)
    (void)title; (void)filter_name; (void)filter_patterns;
    return "";

#else
    // Seed the starting dir + suggested name when a default is given.
    const std::string start = default_path ? default_path : "";
    int code = 0;
    std::string path = run_dialog("zenity --file-selection --save --confirm-overwrite --title=" + shell_quoted(title) +
                                  (start.empty() ? "" : " --filename=" + shell_quoted(start)) +
                                  " --file-filter=" + shell_quoted(std::string(filter_name) + " | " + filter_patterns) +
                                  " 2>/dev/null", &code);
    if (!path.empty() || code == 1 || code == 5) return path;  // chosen or cancelled
    return run_dialog("kdialog --getsavefilename " + shell_quoted(start.empty() ? "." : start) + " " +
                      shell_quoted(filter_patterns) + " --title " + shell_quoted(title) + " 2>/dev/null", &code);
#endif
}
