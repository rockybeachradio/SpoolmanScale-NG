#pragma once
#include <stdint.h>

// Which requests may be throttled.
//
// Everything the user starts - a spool placed on the pad, a tag read, a
// button, a flow, a save, a link, a copy, an archive, an unlink, and every
// request a WebUI action causes - is interactive and is never throttled.
// Only the scale's own periodic background traffic is: the health check, the
// FilaMan heartbeat, the AMS presence check, the recheck of an unknown tag,
// the scheduled update check and the other timed syncs.
//
// A request is interactive unless the current task is inside a
// BackendBackgroundScope. Worker tasks inherit the class of the task that
// started them (backendTaskClassCapture / backendTaskClassAdopt).

// Internal result: the request was not sent because a background limit
// applied. Not a network failure; the caller tries again later.
constexpr int BACKEND_HTTP_DEFERRED = -100;

inline bool backendIsDeferred(int code) { return code == BACKEND_HTTP_DEFERRED; }

bool backendRequestInteractive();
// Marks the current task as running background work while alive.
class BackendBackgroundScope {
 public:
  BackendBackgroundScope();
  ~BackendBackgroundScope();
  BackendBackgroundScope(const BackendBackgroundScope&) = delete;
  BackendBackgroundScope& operator=(const BackendBackgroundScope&) = delete;
 private:
  bool entered_;
};

// For worker tasks: remember whether the starting task is background, and
// apply that at the start of the worker.
bool backendTaskClassBackground();
void backendTaskClassAdopt(bool background);
