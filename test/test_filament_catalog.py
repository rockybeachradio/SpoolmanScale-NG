"""Compile the firmware filament catalogue against stubbed FilaMan and Spoolman."""
import re
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]

prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <string>
#include <vector>
#include <atomic>
#include <ArduinoJson.h>
#include "services/filament_catalog.h"
#include "services/backend_guard_rules.h"

struct String : std::string {
  String(const char* s=""):std::string(s){}
  String(const std::string& s):std::string(s){}
  String(int n):std::string(std::to_string(n)){}
};
static String operator+(const String& a,int b){return String(std::string(a)+std::to_string(b));}
static String operator+(const String& a,const String& b){return String(std::string(a)+std::string(b));}
static String operator+(const String& a,const char* b){return String(std::string(a)+b);}

#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_INTERNAL 2
#define pdPASS 1
enum BackendMode { BACKEND_SPOOLMAN=0, BACKEND_FILAMAN=1, BACKEND_BAMBUDDY=2 };
#define BACKEND_NOT_SUPPORTED (-90)
struct LogGate {};
static uint32_t now=1000;
static uint32_t generation=1;
static BackendMode mode=BACKEND_FILAMAN;
static bool heap=true, failFilaments=false, empty=false, many=false;
static char cfg_spoolman_base[80]="https://filaman.test";
static std::vector<std::string> calls;

static uint32_t millis(){return now;}
static void* heap_caps_malloc(size_t n,int){return malloc(n);}
static void* heap_caps_realloc(void* p,size_t n,int){return realloc(p,n);}
static void heap_caps_free(void* p){free(p);}
static size_t heap_caps_get_largest_free_block(int){return 200000;}
static void logSD(const char*){}
template<class... A> static void logSDf(const char*,A...){}
static uint32_t backendGeneration(){return generation;}
static const char* backendBaseUrl(){return cfg_spoolman_base;}
static BackendMode backendMode(){return mode;}
static bool backendIsFilaMan(){return mode==BACKEND_FILAMAN;}
static const char* filamanApiKey(){return "stub";}
static bool backendUrlIsHttps(const char*){return true;}
static bool backendExternalHeapReady(bool=true){return heap;}
static uint32_t workerFloorBackend(){return 0;}
static bool workerHeapReady(const char*,uint32_t,size_t,LogGate*){return heap;}
static void vTaskDelete(void*){}
static int xTaskCreatePinnedToCore(void(*fn)(void*),const char*,int,void*,int,void*,int){fn(nullptr);return pdPASS;}
static void utf8Cut(const char* s,size_t m,char* out,size_t n){size_t k=0;while(s&&s[k]&&k<m&&k+1<n){out[k]=s[k];++k;}out[k]=0;}
static float spoolTare(JsonVariantConst sp){return sp["spool_weight"]|0.0f;}

static int answer(const char* path,JsonDocument& d,JsonDocument* filter,const std::string& json,int code=200){
  calls.push_back(path);
  if(code!=200)return code;
  DeserializationError e=filter?deserializeJson(d,json,DeserializationOption::Filter(*filter)):deserializeJson(d,json);
  assert(!e);
  return 200;
}
static int filamanGetJson(const char*,const char*,const char* path,JsonDocument& d,JsonDocument& filter,uint32_t){
  std::string p(path);
  if(p.find("/api/v1/manufacturers?")==0)
    return answer(path,d,&filter,R"({"items":[{"id":1,"name":"Nobufil","empty_spool_weight_g":180}],"page":1,"page_size":100,"total":1})");
  if(p.find("/api/v1/filaments?")==0){
    if(failFilaments)return answer(path,d,&filter,"",500);
    if(empty)return answer(path,d,&filter,R"({"items":[],"page":1,"total":0})");
    if(many){
      JsonDocument out;
      JsonArray a=out["items"].to<JsonArray>();
      int page=atoi(p.substr(p.rfind("&page=")+6).c_str());
      int first=(page-1)*100,last=first+100;
      if(last>105)last=105;
      for(int i=first;i<last;++i){
        JsonObject f=a.add<JsonObject>();
        f["id"]=i+1;f["designation"]=std::string("Filament ")+std::to_string(i+1);
        f["material_type"]="PLA";f["manufacturer_id"]=1;
      }
      out["total"]=105;
      std::string json;serializeJson(out,json);
      return answer(path,d,&filter,json);
    }
    // Oxford Caramel has four spools; Astro Black has none.
    return answer(path,d,&filter,R"({"items":[
      {"id":11,"designation":"Oxford Caramel","material_type":"PLA","manufacturer_id":1,"raw_material_weight_g":1000,"colors":[{"color":{"hex_code":"#AA7744"}}]},
      {"id":12,"designation":"Astro Black","material_type":"PLA","manufacturer_id":1,"raw_material_weight_g":1000,"colors":[{"color":{"hex_code":"111111"}}]}
    ],"page":1,"page_size":100,"total":2})");
  }
  assert(false);return 404;
}
static int spoolmanGetJson(const char*,const char* path,JsonDocument& d,uint32_t,JsonDocument* filter=nullptr,DeserializationError* =nullptr){
  std::string p(path);
  if(p=="/api/v1/vendor")return answer(path,d,filter,R"([{"id":3,"name":"Prusament","empty_spool_weight":200}])");
  if(p.find("/api/v1/filament?")==0)
    return answer(path,d,filter,R"([{"id":21,"name":"Galaxy","material":"PETG","color_hex":"222222","weight":1000,"vendor":{"id":3,"name":"Prusament"}}])");
  assert(false);return 404;
}
static int backendGetSpoolListJson(const char*,bool,JsonDocument& d,uint32_t,JsonDocument* filter){
  return answer("/existing-spools",d,filter,R"([
    {"id":1,"spool_weight":180,"filament":{"id":11,"name":"Oxford Caramel","material":"PLA","vendor":{"name":"Nobufil"}}},
    {"id":2,"spool_weight":180,"filament":{"id":11,"name":"Oxford Caramel","material":"PLA","vendor":{"name":"Nobufil"}}},
    {"id":3,"spool_weight":180,"filament":{"id":11,"name":"Oxford Caramel","material":"PLA","vendor":{"name":"Nobufil"}}},
    {"id":4,"spool_weight":180,"filament":{"id":11,"name":"Oxford Caramel","material":"PLA","vendor":{"name":"Nobufil"}}}
  ])");
}
'''

suffix = r'''
static void fresh(){++generation;filamentCatalogTick();calls.clear();}
int main(){
  // Merely running the periodic tick never fetches anything.
  filamentCatalogTick();assert(calls.empty());

  assert(filamentCatalogLoad()==200);
  assert(filamentCatalogCount()==2);
  assert(strcmp(filamentCatalogAt(0)->name,"Oxford Caramel")==0);
  assert(strcmp(filamentCatalogAt(1)->name,"Astro Black")==0);
  assert(strcmp(filamentCatalogAt(1)->vendor,"Nobufil")==0);
  assert(filamentCatalogAt(1)->id==12);
  assert(filamentCatalogAt(1)->spool_weight==180);
  assert(!filamentCatalogFallback());
  assert(calls.size()==2);
  for(int i=0;i<20;++i){now+=900;filamentCatalogTick();assert(filamentCatalogLoad()==200);}
  assert(calls.size()==2);

  // Expiry frees the cache without fetching; the next opening refreshes it.
  now+=300000;filamentCatalogTick();assert(calls.size()==2);
  assert(filamentCatalogStartAsync());assert(calls.size()==4);

  fresh();many=true;
  assert(filamentCatalogLoad()==200);assert(filamentCatalogCount()==105);
  assert(calls.size()==3);assert(calls.back().find("&page=2")!=std::string::npos);

  fresh();many=false;empty=true;
  assert(filamentCatalogLoad()==200);assert(filamentCatalogCount()==0);
  assert(!filamentCatalogFallback());assert(calls.size()==2);
  now+=60000;assert(filamentCatalogLoad()==200);assert(calls.size()==2);

  fresh();empty=false;failFilaments=true;
  assert(filamentCatalogLoad()==200);
  assert(filamentCatalogFallback()&&filamentCatalogCount()==1);
  assert(strcmp(filamentCatalogAt(0)->name,"Oxford Caramel")==0);
  size_t n=calls.size();
  assert(filamentCatalogLoad()==200&&calls.size()==n);

  fresh();heap=false;calls.clear();
  assert(filamentCatalogLoad()==-8);
  for(int i=0;i<10;++i)assert(filamentCatalogLoad()==-8);
  assert(calls.empty());

  fresh();heap=true;failFilaments=false;mode=BACKEND_SPOOLMAN;
  assert(filamentCatalogLoad()==200&&filamentCatalogCount()==1);
  assert(strcmp(filamentCatalogAt(0)->vendor,"Prusament")==0);
  assert(filamentCatalogAt(0)->spool_weight==200);
  assert(calls.size()==2&&calls[0]=="/api/v1/vendor");

  fresh();mode=BACKEND_BAMBUDDY;
  assert(!filamentCatalogSupported());assert(calls.empty());
  puts("filament catalogue: ok (FilaMan filament with zero spools, pagination, cache, fallback, low heap, Spoolman)");
}
'''

source = (root / "src/services/filament_catalog.cpp").read_text(encoding="utf-8")
source = re.sub(r'^#include.*$', '', source, flags=re.M)
with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "catalog.cpp"
    binary = Path(tmp) / "catalog"
    cpp.write_text(prefix + source + suffix, encoding="utf-8")
    subprocess.run(["c++", "-std=c++17", f"-I{root / 'src'}",
                    f"-I{root / '.pio/libdeps/wt32-sc01-plus/ArduinoJson/src'}",
                    str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
