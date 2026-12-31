#include "services/server_reach.h"

#include <Arduino.h>
#include <HTTPClient.h>   // the HTTPC_ERROR_ codes, nothing is requested here
#include <WiFi.h>

#include "app/app_state.h"
#include "hardware/sd_logger.h"
#include "hardware/sound.h"
#include "services/backend_api.h"
#include "services/server_refusal.h"
#include "services/backend_guard_rules.h"
#include "services/backend_request_class.h"
#include "app/backend_switch.h"

static bool s_popup_pending        = false;
// The placement lookup's one popup per outage has been used up.
static bool s_placement_popup_used = false;

// The backend went from answering to silent. Heard only when nobody is
// waiting at the display for that request, which shows its own popup, and
// only while the WiFi is up: a WiFi loss has played the tone already.
static void announceLost(bool user_action) {
  if (user_action || WiFi.status() != WL_CONNECTED) return;
  soundPlay(SND_LINK_LOST);
}

void serverReachLost() { announceLost(false); }

bool serverReachIsNetworkFailure(int code) {
  switch (code) {
    case HTTPC_ERROR_CONNECTION_REFUSED:
    case HTTPC_ERROR_SEND_PAYLOAD_FAILED:
    case HTTPC_ERROR_NOT_CONNECTED:
    case HTTPC_ERROR_CONNECTION_LOST:
    case HTTPC_ERROR_NO_HTTP_SERVER:
    case HTTPC_ERROR_READ_TIMEOUT:
    // A reverse proxy in front of the backend answers for it when the server
    // behind is gone: Caddy says 502 for a stopped FilaMan. Nothing reached
    // the backend either way, and "API error" sent the user nowhere.
    case HTTP_CODE_BAD_GATEWAY:
    case HTTP_CODE_SERVICE_UNAVAILABLE:
    case HTTP_CODE_GATEWAY_TIMEOUT:
      return true;
    default:
      return false;
  }
}

static BackendOutage s_outage;
static uint32_t s_outage_gen = 0;

bool serverReachHeartbeat(int code, bool ok) {
  if (s_outage_gen != backendGeneration()) {
    s_outage_gen = backendGeneration();
    s_outage = BackendOutage{};
  }
  const bool down = s_outage.note(millis(), ok);
  if (down && sm_reachable) {
    logSDf("Server: unreachable (HTTP %d) after %u consecutive failed checks", code, (unsigned)s_outage.failures);
    sm_reachable = false;
  }
  return down;
}

int serverReachNote(int code, bool user_action) {
  // Postponed by a background limit or a busy queue: not a server failure.
  if (backendIsDeferred(code)) return code;
  serverRefusalNote(code, user_action);
  if (!serverReachIsNetworkFailure(code)) return code;

  // Individual requests, including locally postponed ones, do not change the
  // connection status. The periodic checks decide after repeated failures.
  if (sm_reachable) {
    if (user_action) s_popup_pending = true;
    return code;
  }
  if (!user_action) {
    if (s_placement_popup_used) return code;
    s_placement_popup_used = true;
  }
  s_popup_pending = true;
  return code;
}

int amsReachNote(int code, bool user_action) {
  if (!backendAmsIsSeparateServer()) return serverReachNote(code, user_action);
  if (code != 200) logSDf("AMS source: HTTP %d, not counted against the backend", code);
  return code;
}

void serverReachRestored() {
  s_placement_popup_used = false;
}

bool serverReachPopupTake() {
  if (!s_popup_pending) return false;
  s_popup_pending = false;
  return true;
}
