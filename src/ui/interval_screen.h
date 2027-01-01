#pragma once
#include <lvgl.h>
// Settings > Backend > More options: background intervals.
void addIntervalRow(lv_obj_t* list);
void intervalScreenTick();
void intervalScreenDismiss();
