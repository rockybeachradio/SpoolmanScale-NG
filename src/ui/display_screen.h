#pragma once

enum DisplayPage {
  DISP_PAGE_DISPLAY = 0,
  DISP_PAGE_ENERGY  = 1,
  DISP_PAGE_SOUND   = 2,
  DISP_PAGE_LAYOUT  = 3,
};

void buildDisplayScreen();
void showDisplaySubScreen(int page);
