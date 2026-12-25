#pragma once
#include <string>

// Why the app ended when nobody closed it. One line per such end goes to
// stderr and to <dir>/exit.log. A kill that no process can see coming (out of
// memory, power loss) is written down by the next start.

void        exit_log_start(const std::string& dir);
void        exit_log_line(const char* text);
void        exit_log_finish();      // the app is closing in order; nothing to report from here on
const char* exit_log_requested();   // name of the signal that asked the app to close, or null
