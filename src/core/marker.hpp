// marker.hpp — file-based test-state markers.
//
// Lets the user mark where they are in a test scenario without restarting the
// game. Workflow:
//   1. User writes a single line into
//        %LOCALAPPDATA%\FiveM\FiveM.app\plugins\mhfx_marker.txt
//      e.g. via   `echo phone_open > mhfx_marker.txt`   from a cmd window.
//   2. The plugin polls this file once per second from inside vtPresent.
//   3. When seen, the file is consumed (read + deleted), a "MARKER:"
//      line is emitted, and the next N FrameTracker dumps are tagged with
//      the label so the post-hoc diff script can correlate them.
//
// Cost: one stat() ~once per second. Negligible.

#pragma once

#include <cstddef>

namespace mhfx::core::marker {

// Called from vtPresent. Internal counter rate-limits to ~1 fopen/sec.
void poll();

// FrameTracker calls this in its dump path. If a marker is active, copies the
// label into out (NUL-terminated, max out_size-1 chars) and decrements the
// "remaining tagged dumps" counter. Returns false if no marker is active.
bool consume_for_dump(char* out, size_t out_size);

} // namespace mhfx::core::marker
