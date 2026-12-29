#pragma once
#include <stdint.h>

// The complete filament catalogue of FilaMan or Spoolman, including filaments
// that have no spool yet. Shared by the display and the WebUI.
struct CatalogFilament {
  int   id;
  int   template_id;     // existing spool, only for the spool-list fallback
  char  vendor[48];
  char  name[64];
  char  material[24];
  char  color[12];       // without '#'
  float weight;
  float spool_weight;
  float price;
};

bool filamentCatalogSupported();
// Loads when the flow opens. Cached results, empty results and failures are
// returned without network traffic until their time is up.
int  filamentCatalogLoad();
bool filamentCatalogCached();
bool filamentCatalogStartAsync();
bool filamentCatalogBusy();
bool filamentCatalogFallback();
int  filamentCatalogCount();
const CatalogFilament* filamentCatalogAt(int i);
void filamentCatalogTick();
