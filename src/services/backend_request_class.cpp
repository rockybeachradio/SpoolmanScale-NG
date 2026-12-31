#include "services/backend_request_class.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace {
struct Slot { TaskHandle_t task; uint8_t depth; };
constexpr int SLOTS = 8;
Slot s_slots[SLOTS] = {};
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
}

bool backendRequestInteractive() {
  const TaskHandle_t me = xTaskGetCurrentTaskHandle();
  bool background = false;
  portENTER_CRITICAL(&s_mux);
  for (auto& s : s_slots)
    if (s.task == me && s.depth) { background = true; break; }
  portEXIT_CRITICAL(&s_mux);
  return !background;
}

BackendBackgroundScope::BackendBackgroundScope() : entered_(false) {
  const TaskHandle_t me = xTaskGetCurrentTaskHandle();
  portENTER_CRITICAL(&s_mux);
  Slot* free_slot = nullptr;
  for (auto& s : s_slots) {
    if (s.task == me) { if (s.depth < 255) s.depth++; entered_ = true; break; }
    if (!free_slot && (!s.task || !s.depth)) free_slot = &s;
  }
  if (!entered_ && free_slot) { free_slot->task = me; free_slot->depth = 1; entered_ = true; }
  portEXIT_CRITICAL(&s_mux);
}

BackendBackgroundScope::~BackendBackgroundScope() {
  if (!entered_) return;
  const TaskHandle_t me = xTaskGetCurrentTaskHandle();
  portENTER_CRITICAL(&s_mux);
  for (auto& s : s_slots)
    if (s.task == me && s.depth) { if (--s.depth == 0) s.task = nullptr; break; }
  portEXIT_CRITICAL(&s_mux);
}

bool backendTaskClassBackground() { return !backendRequestInteractive(); }

void backendTaskClassAdopt(bool background) {
  if (background) {
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&s_mux);
    Slot* free_slot = nullptr;
    bool found = false;
    for (auto& s : s_slots) {
      if (s.task == me) { if (!s.depth) s.depth = 1; found = true; break; }
      if (!free_slot && (!s.task || !s.depth)) free_slot = &s;
    }
    if (!found && free_slot) { free_slot->task = me; free_slot->depth = 1; }
    portEXIT_CRITICAL(&s_mux);
  }
}
