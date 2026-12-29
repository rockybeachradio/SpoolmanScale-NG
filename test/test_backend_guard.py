"""Host simulation of the global backend guard and of a spool left on the pad
for 30 minutes with the WebUI open (services/backend_guard_rules.h)."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r"""
#include "services/backend_guard_rules.h"
#include "services/recheck_pace.h"
#include <cassert>
#include <cstdio>

enum Case { UNKNOWN, NO_TAG, KNOWN };

static void simulate(Case kind, const char* name) {
  BackendBucket b;
  int total = 0, per[30] = {}, probes = 0, rejected = 0, polls = 0;
  auto req = [&](uint32_t t, bool write) {
    if (b.take(t, write)) { total++; per[t / 60000]++; }
    else rejected++;
  };
  uint32_t next_probe = recheckPacedGap(0, 4000);
  for (uint32_t t = 0; t < 1800000; t += 100) {
    if (t == 0) {
      // FilaMan, one page per list. Unknown: scan, search, stamp, active and
      // archived list. Known: scan, search, location names, one weight write.
      // Second spelling: a FilaMan search by the other identifier is not sent.
      if (kind == UNKNOWN) for (int i = 0; i < 5; i++) req(t, i == 0);
      if (kind == KNOWN) for (int i = 0; i < 4; i++) req(t, i == 0 || i == 3);
    }
    if (t % 900 == 0) polls++;          // /api/scale/live: local state only
    if (t % 30000 == 0) req(t, false);  // health
    if (t % 60000 == 100) req(t, true); // heartbeat
    if (t == 20000 || (t > 20000 && (t - 20000) % 300000 == 0))
      req(t, false);                    // AMS presence (known printer)
    if (kind == UNKNOWN && t >= next_probe) {
      const uint32_t gap = recheckPacedGap(t, 4000);
      if (gap) {
        req(t, false);
        probes++;
        next_probe = t + recheckPacedGap(t, 4000);
      }
    }
  }
  assert(rejected == 0);
  int peak = 0;
  for (int i = 0; i < 30; i++) if (per[i] > peak) peak = per[i];
  printf("%s: total=%d avg=%.2f/min minute1=%d peak=%d later=%d..%d probes=%d polls=%d\n",
         name, total, total / 30.0, per[0], peak, per[10], per[29], probes, polls);
}

int main() {
  BackendBucket b;
  int n = 0;
  for (int i = 0; i < 1000; i++) if (b.take(1000, false)) n++;
  assert(n == (int)(BACKEND_GUARD_BURST - BACKEND_GUARD_RESERVE));
  int writes = 0;
  for (int i = 0; i < 100; i++) if (b.take(1000, true)) writes++;
  assert(writes == (int)BACKEND_GUARD_RESERVE);
  int later = 0;
  for (uint32_t t = 1100; t <= 61000; t += 100) if (b.take(t, true)) later++;
  assert(later >= 119 && later <= 121);

  // millis() rollover
  BackendBucket w;
  w.refill(0xFFFFFF00u);
  for (int i = 0; i < 60; i++) w.take(0xFFFFFF00u, true);
  assert(!w.take(0xFFFFFF00u, true));
  assert(w.take(1000u, true));

  BackendCircuit c;
  assert(!c.note(0, true)); assert(!c.note(1, true)); assert(c.note(2, true));
  assert(c.blocked(100) && c.pause_ms == 15000);
  assert(c.note(20000, true) && c.pause_ms == 30000);
  for (int i = 0; i < 20; i++) c.note(30000 + i, true);
  assert(c.pause_ms == 180000);
  c.note(40000, false);
  assert(!c.blocked(40000));

  assert(!backendHeapAllows(20000, 20000, true, false));
  assert(!backendHeapAllows(60000, 7000, true, false));
  assert(!backendHeapAllows(28000, 20000, true, true));
  assert(backendHeapAllows(28000, 20000, true, false));
  assert(backendHeapAllows(25000, 8000, false, true));

  simulate(UNKNOWN, "unknown tag");
  simulate(NO_TAG, "no tag");
  simulate(KNOWN, "known spool");
}
"""

with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "t.cpp"
    binary = Path(tmp) / "t"
    cpp.write_text(source, encoding="utf-8")
    subprocess.run(["c++", "-std=c++17", f"-I{root / 'src'}", str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("backend guard: ok")
