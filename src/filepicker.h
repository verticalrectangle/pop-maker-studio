#pragma once
#include <string>

// Open a native OS file picker dialog.
// Returns the selected path, or empty string if cancelled.
// filter_name: human label e.g. "Audio & Video"
// filter_patterns: space-separated globs e.g. "*.wav *.mp3 *.mp4"
std::string filepicker_open(const char* title,
                             const char* filter_name,
                             const char* filter_patterns);

std::string filepicker_folder(const char* title);

// Save-as file picker. Returns the chosen path (with extension appended if needed)
// or empty string if cancelled. default_path (optional) seeds the dialog's
// starting directory + suggested filename (e.g. "<dir>/Untitled.pms").
std::string filepicker_save(const char* title,
                             const char* filter_name,
                             const char* filter_patterns,
                             const char* default_path = nullptr);
