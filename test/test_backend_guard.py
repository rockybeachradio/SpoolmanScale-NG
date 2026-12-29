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
#include <map>
#include <string>
#include <vector>

struct Ep {
  int count=0, suppressed=0, code=0;
  bool cached=false;
  uint32_t at=0, ttl=0;
  BackendEndpointRate rate;
};
struct Sim {
  BackendBucket b;
  std::map<std::string,Ep> eps;
  int total=0,per[30]={},suppressed=0,throttled=0;
  void req(uint32_t t,const std::string& ep,int result=200) {
    Ep& e=eps[ep];
    const bool write=ep.rfind("GET ",0)!=0;
    if(!write && e.cached && (uint32_t)(t-e.at)<e.ttl){++e.suppressed;++suppressed;return;}
    bool warn=false;
    if(!e.rate.allow(t,warn) && write==false){++e.suppressed;++suppressed;++throttled;return;}
    if(!b.take(t,write)){++e.suppressed;++suppressed;++throttled;return;}
    e.rate.add(t);++e.count;++total;++per[t/60000];
    e.code=result;e.at=t;e.cached=true;
    e.ttl=result==404?600000U:BACKEND_MIN_INTERVAL_MS;
    if(write && ep!="POST /api/v1/devices/heartbeat")
      for(auto& p:eps) if(p.second.code!=404)p.second.cached=false;
  }
};

struct Flow { const char* name; std::vector<std::string> open; uint32_t localTtl; bool unknown; int db; };

static void simulate(const Flow& f,bool reopen) {
  Sim s;
  bool fdbSeen=false;uint32_t fdbAt=0;
  uint32_t nextProbe=recheckPacedGap(0,4000);
  bool opened=false;uint32_t openedAt=0;
  for(uint32_t t=0;t<1800000U;t+=100U){
    if(t%30000U==0)s.req(t,"GET /health");
    if(t%60000U==100U)s.req(t,"POST /api/v1/devices/heartbeat");
    if(t==20000U || (t>20000U && (t-20000U)%300000U==0))s.req(t,"GET /api/v1/ams/presence");
    if(f.unknown && t>=nextProbe){
      s.req(t,"POST /api/v1/tag/scan");
      nextProbe=t+recheckPacedGap(t,4000);
    }
    // Opening once, or deliberately reopening every 30 seconds.
    if(t==1000U || (reopen && t>1000U && (t-1000U)%30000U==0)){
      if(f.db){
        // The inactive plugin remains cached for ten minutes. Only an explicit
        // opening after expiry can ask the server again.
        if(!fdbSeen || (uint32_t)(t-fdbAt)>=600000U){
          s.req(t,"GET /api/v1/filamentdb/status",404);
          fdbSeen=true;fdbAt=t;
        }
      }else{
        if(!opened || f.localTtl==0 || (uint32_t)(t-openedAt)>=f.localTtl){
          for(const auto& e:f.open)s.req(t,e);
          opened=true;openedAt=t;
        }
      }
    }
    // The New from Database drawer may poll the local web handler every 800 ms.
    // Those polls are local; only the opening above reaches the backend.
  }
  std::string ep;
  printf("%s%s: total=%d avg=%.2f/min minute1=%d peak=%d later=%d suppressed=%d throttled=%d\n",
         f.name,reopen?" [reopen 30s]":"",s.total,s.total/30.0,s.per[0],
         [&](){int m=0;for(int x:s.per)if(x>m)m=x;return m;}(),s.per[29],s.suppressed,s.throttled);
  for(auto& p:s.eps) if(p.second.count){
    printf("   %-40s %3d  %.2f/min\n",p.first.c_str(),p.second.count,p.second.count/30.0);
  }
  if(f.db)assert(s.eps["GET /api/v1/filamentdb/status"].count<=3);
  if(!reopen)assert(s.throttled==0);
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
  assert(later >= 29 && later <= 31);

  // millis() rollover
  BackendBucket w;
  w.refill(0xFFFFFF00u);
  for (int i = 0; i < 60; i++) w.take(0xFFFFFF00u, true);
  assert(!w.take(0xFFFFFF00u, true));
  assert(!w.take(1000u, true));
  assert(w.take(3000u, true));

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

  BackendEndpointRate rate;
  int warnings=0,sent=0;
  for(int i=0;i<20;++i){
    bool warn=false;
    if(rate.allow(1000+i*100,warn)){rate.add(1000+i*100);++sent;}
    if(warn)++warnings;
  }
  assert(sent==6&&warnings==1);
  bool warn=false;
  assert(rate.allow(62000,warn));

  BackendOutage outage;
  assert(!outage.note(0,false));
  assert(!outage.note(60000,false));
  assert(outage.note(120000,false));

  const std::vector<Flow> flows={
    {"idle",{},0,false,0},
    {"unknown tag",{"POST /api/v1/tag/scan","GET /api/v1/spools?active","GET /api/v1/spools?archived"},0,true,0},
    {"no tag",{},0,false,0},
    {"known spool",{"POST /api/v1/tag/scan","GET /api/v1/spools/{id}","PATCH /api/v1/spools/{id}"},0,false,0},
    {"New from Filament",{"GET /api/v1/manufacturers","GET /api/v1/filaments"},300000,false,0},
    {"Link by Spool ID",{"GET /api/v1/spools/{id}","GET /api/v1/spools?search","PATCH /api/v1/spools/{id}"},0,false,0},
    {"Copy by Spool ID",{"GET /api/v1/spools/{id}"},2000,false,0},
    {"Copy active spool",{"GET /api/v1/spools?active"},15000,false,0},
    {"Copy archived spool",{"GET /api/v1/spools?archived"},15000,false,0},
    {"New from Database 404",{},0,false,1},
    {"New from Database active",{"GET /api/v1/filamentdb/status","GET /api/v1/filamentdb/manufacturers","GET /api/v1/filamentdb/filaments"},2000,false,0},
    {"Settings pages",{},0,false,0},
    {"Firmware page",{},0,false,0},
  };
  for(const auto& f:flows)simulate(f,false);
  for(const auto& f:flows)
    if(!f.open.empty()&&!f.unknown&&std::string(f.name)!="known spool"&&std::string(f.name)!="Link by Spool ID")
      simulate(f,true);
  simulate(flows[9],true);
}
"""

with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "t.cpp"
    binary = Path(tmp) / "t"
    cpp.write_text(source, encoding="utf-8")
    subprocess.run(["c++", "-std=c++17", f"-I{root / 'src'}", str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("backend guard: ok")
