#include "web/web_shell.h"

#include <string.h>

#include <ArduinoJson.h>   // before lang.h: T() collides with its template parameter

#include "app_config.h"
#include "lang.h"
#include "services/backend.h"
#include "app/app_state.h"
#include "services/device_name.h"
#include "services/wifi_manager.h"
#include "ui/theme.h"
#include "web/web_access.h"
#include "web/web_pages.h"
#include "web/web_static.h"

// The mark the pages show and the tab icon, served from /logo.jpg and
// /favicon.jpg by web_assets.cpp rather than pasted into every page. As a
// data URI it was 7.1 kB of base64 the browser could not cache, rebuilt on
// the heap for every request.
static const char LOGO_B64[] =
  "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAQDAwMDAgQDAwMEBAQFBgoGBgUFBgwICQcKDgwPDg4M"
  "DQ0PERYTDxAVEQ0NExoTFRcYGRkZDxIbHRsYHRYYGRj/2wBDAQQEBAYFBgsGBgsYEA0QGBgYGBgY"
  "GBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBgYGBj/wAARCACWAJYDASIA"
  "AhEBAxEB/8QAHAAAAQQDAQAAAAAAAAAAAAAAAAECAwYEBQcI/8QAQxAAAQIEBAQDAwkFBgcAAAAA"
  "AQIDAAQFEQYSITEHQVFhEyJxFDKBI0JSYnKRobHwCBbB0fEVJSeCkuEzNERTY6Ky/8QAGwEBAAID"
  "AQEAAAAAAAAAAAAAAAEFAwQGAgf/xAArEQACAgICAQQBAgcBAAAAAAAAAQIDBBEFITEGEiJBE2Gx"
  "FDJCUXGBkdH/2gAMAwEAAhEDEQA/APEsEEKBc2jMeRIIdkPWDLbnADYIdl7wZe8NjQ2CHZNN4XJq"
  "Nd4AZBEngq0vpcXBV5QfiYCyQQMySTsEqCvyMCdEcEP8OwOuxsYQotzgQNghcptBlhsCQQuWC0Ng"
  "SCCxggAggggAhUe+ISFR74gCXnAbQQQJ2N5wQ7L2hQg5hYE6XIO1v1ziNDYiE5r6gW1JJ2HO/aOy"
  "cPOAOIMTyDNfxLMDDVAWpK2X5lu788nc+A2dbfXVp2MWbhLwppmHMPS3EriZItFKk+00ehzmiXU3"
  "8s3Mj6HNDXzzqdNIuNUr9axjUFz05NPsy7gHhoVot5J620SnogaCKzP5GGLF7fZdcXw1ufLaXxEk"
  "sM8GsJupRT8OM1KdSjKZyplU085rrdsEIST6RLUaFw2xRLmXqGFJKVJN0usSxl1IP+QiIpeUalEB"
  "tCW2h2H59YlOa5vYZvgI5afqG339Lo7GPpGhQ7fZwjiVwpmcDFuq0ycdqNBfXkRMOJGeXUfmOW3H"
  "RWkc2ULG1ttI9czsmio0icpM6grlJpHhusq+eN9uxAIPaOMYm4NVKUcL2Gpr+0EHaSeNnx2SQLLP"
  "Y694v+P52m/UJ9SOX5L05fjbnD5R/Q5bsmE0iyTeBsXyEot+bwrWpdtAzKU5JqAA/G0V2xFxZKik"
  "ajpF558HONa8jOUJDiLW76w07wIA7Q2HHaGxKAQQQRICFR74hIVHviAJYIIDvaAHC9vKSTyG5Pf/"
  "AGjtvAPhxIVydm8e4oYZmMN0NwXlSdJ+csFNsa6ZU6LX2IHKOS4eolQxHiiQodJZU7PT0wiXYQnd"
  "S1mwt6DMon6pj1Zjb2TDNJovCTCzhVTac2WZh5v/AKhy/wAu6r7a8yQeSUiNTLvVNbZv8dhvKuUP"
  "o1lTrU5xExS7XJt5apFDt2k2sl5Q0CrfQFrJHQCNv4QQ0EXTrYkjnEsrIsysq2mXyoQkaJA0Hb0h"
  "6kIFg2ASkfdzj59mWPIm3I+r4bhjxVUFrRiqUSvXKUg2F+UBuqy7gnluYkdbIJIKQAb6b7axa8MY"
  "bknKccQ4hSo01lwttSoUQZ10fNBGyE7qV8I1qced01XFG3l51WLS7pvwYlCwa5PyLdZq02KbSlHK"
  "04geJMTdvmtJ20OhUdAD1EWJufp9Ga9kocg1TkHRbg+Ufd9XTqfhGBWa3MVSZzuu6gBHhNjK20ge"
  "6hA2A7c41BmFOkpFgScu2x10H8jrtaO2weKqx4r3LbPlvKc7kZs33qP9kWE1x5T3h+0TCxv5nbj1"
  "v/CKDxD4TYex1SnJqmsy1Or6E52ZtpFg8fovJG4O19xG7S9kAl1kqcOxWSf6/mLxnS77iVpbbzE6"
  "EEm4TfQgfdb8DFquvBSNHhqp06epNVfplRllS01LOKadZUb5FA6i/P15iMTS2wjuX7SWHWJPFtNx"
  "KwlLSakypp5IFvlWxoT3y2Hwjhulu+gt+cZ09rZjY07GGQ87GGR6QCCCCJAQqPfEJCo98QBLAR9w"
  "3ghyAkLT4hsnMCrsIBeezvn7NlDEjPYg4kTTXkocr7LIZ0iypx8EBSTyKEJJ/wA0WbDThqFUm624"
  "VKVNLUhKl6nIk2/G0YdLSrC37JNAlZdCxNVp56qTLSzZRKleEj0GVF43VHl0ylPZbZGZLacgt2AH"
  "8I5Hn8lp+1H0D0ngqVbtZv8Ayh85R8mCSO3aI3CVLUGzc9AO0QIcWUFCLg2J1ieVS4sgFCkk6Zh6"
  "RzMZ9dnU2Y7/AJkbegUB3ENebp6FpYQrMt2YUbBplI87l+Vht3tG8r1ZZmJhqXp7Xs1Ol2hLycsB"
  "/wANpOiQLakk6qtE7X9yYBD9gmdrQ8dQG7cok+RI6Z1WJirOuKeCnR5VKNyoKtY9e2nTXnaOy4jE"
  "/HD8sl3L9j5xz2c7Lv4eL+Mf3GOuFCs4KTsRfUAdew59DY84ymJCZfbLjbYbB0CnVEfhzBve3pGT"
  "T5Lw2/HmglISr5Ns6JSN/MOve9opda464AoteNNXNzU6ptwtuzEs0Fstkb6ki9u14uUtlBstz8i/"
  "KtNreUlZPkLrZuEjkVfrS8QtpW0oJGigoag/keemnwtG6lZmUqtMamZN9D8rMtBbbiB5VJULj47f"
  "dGhaW5dIWSopJ166xBJR+P0u3McG5aafQFOS9SaSnsFaEDptHlgnQ+u8eqePDgHBZLS1WU5U2N+g"
  "N48rkEX6Rmh4PD8jDsYZEh2MRx7RAQQQRICHI98Q2HINlgwBIQbdIcCAh1SiLeGu4P2DY/fDCdYW"
  "2aXdH/hUP/UxDJR6hx++hLGDKSm/hM02RRYcwWs5/FUZtPfswU5rE6aelorOP5gGYwxNoVcKp0mR"
  "2+RCfzSYyKdPHwN+Qjiearf5tn1L0vZFYmkXBLySU6XKU2/CNvRJRysV+TpaFZBNOpaVY6hB98+o"
  "GsU9iezDLfXb74vfDlwDEM/PmyhTqc681f8A7ix4aYqcej8lsYfqXudeqMadz+kb3FlQE5iGYdlh"
  "aTADLLY5MoGRAA7jcRo5ZtMxUGyCkoHmXfmLXt+vSFn1pQtSAQRfLrrvv6xJSEhLz7iLqSE5dOvP"
  "+h1HWPoSiopxX+j4pOUpP3T8/wDpoeJE8tOGl0iXmFNKmEZXVJNiEckX78z0jyLW5FMjW1y6Tds6"
  "pTbbla0di4s4ln5TidVKcAopaQyWgOd0n/eKbgrCNRxzjZsONqUw0sLeVyte9r/raMkXo8HpHhgz"
  "MynCmjomyorQznAPS2gjYsoC3fLqFquPvN4zJgM02htycuPIEBpFuVuf66iMeSazFtKVWA0udwek"
  "RrvQ+tnNOPKJSp0uhYcVUFSj5UqcSbXSu2gz9BcaR50qtDqlGWBPy1m1aJfaOdC9dNY6PxMxD+8P"
  "F2pzTKj7LJpTT2QNQQg3Uf8AWVRrae8+ZBwOEKacSUBCjcEHfSLuOHF19eStnlShZ34OcEeU9hEc"
  "PWAhxaEgBIUoJH0RfaGRWtJPSN9PaTCCCCIJCFR74hIVPviAHgA7w5OQkhVwDoruI2mGqKvEOKqd"
  "RETCZYzbwQp5Sb+EjUqVbnoCPUiO6VT9nqgOybRo1YqTS202K7Je8X6xB930jNVjzsW4o17squqS"
  "jNlYk5/94uDlKWpeadpd5B8k3USlRW0r7JCiPURlUeptvyoULA7EHcGNjh3hWrD87NJcxPMOMzDP"
  "hOsqYQlKwL5eWhBJPxig1kzeFMRTEs6W1qCvN4RzBXcRW8pwttkfeonQ8D6ipql+PfR0dE4pDiSF"
  "e4dI6dwzmP7hxGrdSTLsj7ObNHAKRiaTnZcFt9KzbUE3UO1o7JwqqKFmuyeYKW40xMBIOuVKrHSO"
  "YxcedeTFTR2vKZsMnj5ut/RZ5i175fKFa/ZialLyTLremZSQU9z/AEhJhBQsoIuDonv0jBScrqXG"
  "1qTlsULTvbl/H4R1X0fNX50yDFPDvCuL6gzP1eWmEzTSfDDzLmQrQDfKu34dL943dIo9Gw3SxKUq"
  "RblGUi5SkXUpXrziBNUmw2AsMEkEhSkKCj3sNPjtGI86uYWn2h0uKGqQPdHfp8fuiUjyZE3Mmamr"
  "ldm90KKbK9CPW8VvHWLEYNwNMzzWVU9MJ9nlGfnKWrT8Bcxt5p5iQk3ZydeQ1LsglSzoBbXf9Hry"
  "jztirEk1jXFJq7ucSTF0SDX0U3sXCOZVsOwBjdxKHZLZgvtUImmlZUvLDYXc3zKdPzidSr47xtyp"
  "I8reiALAREltMqz4VrubKP0eeX8de8JmsLdjHQa1/wAKNy3v/Jzp3/mHPtH84ZCuH5VXdRhI5t+T"
  "oF4CCCCIJCFG8JCpF1AQBZ8CH/ECnKP1yf8AQY77SMQVCnNoLTxeZ38JRuI4BgZQ/f2n6X1WLHrk"
  "VHXX33pRJyp8VIQlQQ2DbU21MXfGrdb2UfJL5o6a3XaRX2vBmh4Dx0BPL0io4t4fzs2wZmmvqKho"
  "CLfnGn9sYyLIWQULDajsEqPKN7TMTVCmqCSrx2RoUr1tFg0yuhL2s89V/CWIKNWFvq8dL4JI0tfu"
  "OvpFq4WY/mqDxCkU1lIQzMgyT8zewAX7t77EKjvCnsOYoY8GcYaS4rcODn26RQcVcHWHUOTNOSFp"
  "INkK/mN4q8niqbZe5dSL3E5m6qHsb+J2ybQpTYfQEqCk2sdx0/XWNUsKGq9b6+UbRQMEY4qWGJFu"
  "gY1ZmXpZs5GKklBWpKeSXQPuBjoC63h5+X9ol6xJOI3zNvJtbvroe0VNmNOt+3RuQvhZ8tjAnMkp"
  "SSTy9YY/OS0jKOPT76Wmmk5luLVa3qToIrVZ4g4dprSmpV41CaBuEy6tB6nlHMK9Xqtid5Pt7gEs"
  "3q3KoPyaNdz1MZaMKVj7PNuTGtdE+NcXzGLpw0+UCm6Mk38JQsZmx3V9W/LbQGNAAJNA5v73HKHL"
  "mGmEKQwoOLVoV229IxCsqUSCSTveL2qmNK1Ep7rpWv5eBw0Nzr9Y63hCdFa2uN4YpSfMoqSlIFyS"
  "bAepitVbFTISqSpvyry/IXPmo6+sRdbGqO35Ioqdj0l0V9tRWt2+oDhAiSGoQltGVN7XvrDo56T2"
  "9l8lpaCCCCIJCFG8JAN4Az6XUnqRV2KjKgF1hV0hWgNwQfzjp9B4jUSru+zzqv7PnVEAtunyLPY9"
  "I5GNTDHpdLgAOvONrHyZ1ePBq5GLC3t+T0JMyjcykq0ClEELSfKe+mkCVutkIdBN72KTsB1jidFx"
  "hX8O2aae9rlb6y72qQOxjpuH8c0SupS0l/2SbUCky74sfgYuKcyFnXgp7cOyvvyixtTIW4gN3BIJ"
  "Ha0b+lYpqEhZD6jMs3sQo2MVtQSW3Esnw1qSADa4v6Qxx5csyCoHy5QVA5rnmb/wjb0jUfb6LfiP"
  "E1Abw8qfU2lydUoNoZUm179fQRzJ2r02aGd+ky/i3PmSLflEuK1BclILAFy8f/mK4onNawtcmMct"
  "PpozVpx72Z7k6zmPhMEdtEiMN191xRzKtbkmISo5bxBNTjEmx4806GW/xV2tvHhyUVvwZYpt6XZk"
  "HbkOgEayo1mUp/kWS8/bRpGp+PQRop/EM7OpLdOHsrBNi4vVxQ6jpGrShDV1k+ZQ8yyfe9YrsjP/"
  "AKaywpwvuwkqFUnKiD7etcuyVWQw2dPjbeIWmWkJSppNtN+o7wqHGXtEKCspCtOXSJIrJScntlhG"
  "KitIIIII8noIIIIAIUbwkG0APBsbw4KvyiO5gCiOceoy0Q1scpII1EY7jKFWte41CgbFPoeUTFRO"
  "5hLx69yGjfUTHFdoiW2ZoioyY08NZ86fRUdIouLKLX2MkpM5XtLy7lkkfz9Y4xlBFiITIkLC0jKo"
  "G4UnQj0I1japzp19PtGndgws8dM7Ni1wmTk0BOQh83HwitrWkJKiQEi9ydoqjmJK29KNSzs+pbbR"
  "ukKQkkH1tc/GMKbnpudb8OZfUpF75RZIPwFo2ZclHXS7NaHHy8SfRuKhiVpCyxTW/HdBsXVe4j+c"
  "V991550zU06t94XOboOwgAAAAAAGwHKCK62+dr+RYVUQrXxQ1tYcbDib2PWIXJNDqiVuum+tr6Rk"
  "QRhMxCxLoYScpJJ3JiaCCACCCCACCCCACCCCACCCCACCCCACCCCACCCCACCCCACCCCACCCCACCCC"
  "ACCCCAP/2Q==";


const char* webShellLogoBase64() { return LOGO_B64; }

// Wraps a translated string as a JavaScript string literal, quotes included.
// Every T() text that ends up inside a <script> block goes through this: the
// German table carries apostrophes and quotation marks, and one unescaped
// quote takes the whole page's script down without a word in the console.
//
// "<" is escaped as well. A literal "</script>" inside a JS string still ends
// the script element as far as the HTML parser is concerned, so a translation
// that ever contained one would break out of it.
String jsStr(const char *in) {
  String o = "\"";
  for (const char *p = in ? in : ""; *p; p++) {
    switch (*p) {
      case '"':  o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n";  break;
      case '\r': break;
      case '<':  o += "\\x3C"; break;
      default:   o += *p;
    }
  }
  o += "\"";
  return o;
}

String jsonEsc(const char *s) {
  String o;
  // The char-at-a-time append below reallocates in steps, and release notes
  // run to several kilobytes. One guess up front costs nothing and saves the
  // chain of copies.
  const size_t n = s ? strlen(s) : 0;
  o.reserve(n + n / 8 + 8);
  for (const char *p = s ? s : ""; *p; p++) {
    if (*p == '"' || *p == '\\') { o += '\\'; o += *p; }
    // Multi-line values arrive with CRLF. The CR is dropped rather than turned
    // into a space, which would leave one at the end of every line.
    else if (*p == '\n')          { o += "\\n"; }
    else if (*p == '\r')          { }
    else if ((uint8_t)*p < 0x20)  { o += ' '; }
    else                          { o += *p; }
  }
  return o;
}

String htmlEsc(const char *s) {
  String o;
  const size_t n = s ? strlen(s) : 0;
  o.reserve(n + 16);
  for (const char *p = s ? s : ""; *p; p++) {
    switch (*p) {
      case '&':  o += "&amp;";  break;
      case '<':  o += "&lt;";   break;
      case '>':  o += "&gt;";   break;
      case '"':  o += "&quot;"; break;
      case '\'': o += "&#39;";  break;
      default:   o += *p;
    }
  }
  return o;
}

// ---------------------------------------------------------------------------
// The palette is the device's own, unchanged. What carries the look is the
// type scale, the state pills and the space - a 720 px column instead of the
// 480 px this was written at when the only viewer anyone pictured was a
// phone.
//
// No web font on purpose. The scale sits on a LAN that may have no route to
// the internet, so a font link would fail silently and drop to whatever the
// browser picked.
// ---------------------------------------------------------------------------
String webShellDocOpen() {
  String h;
  h.reserve(200);
  // The page follows the palette the scale runs, so the stylesheet carries
  // both and this attribute picks one. Not a cached file: a new palette shows
  // on the next page load without a new firmware.
  h += F("<!DOCTYPE html><html data-theme='");
  h += uiThemeKey(uiThemeActive());
  // Both palettes of the family the scale runs, so app.js can pick light or
  // dark before the body is drawn: from the browser when data-tsys says so,
  // or from the backend page the scale sits in as a frame.
  h += F("' data-tdark='");
  h += uiThemeKey(uiThemeInFamily(uiThemeActive(), true));
  h += F("' data-tlight='");
  h += uiThemeKey(uiThemeInFamily(uiThemeActive(), false));
  if (uiWebFollowsSystem()) h += F("' data-tsys='1");
  // Own colours ride along as attributes; app.js lays them over the palette.
  const UiThemeCustom own = uiThemeCustomActive();
  char attr[48];
  if (own.has_accent) {
    snprintf(attr, sizeof(attr), "' data-accent='%06lx", (unsigned long)own.accent);
    h += attr;
  }
  if (own.tone != UI_TONE_NONE || own.strength != UI_TONE_STRENGTH_SAME) {
    snprintf(attr, sizeof(attr), "' data-tone='%d' data-tstr='%u", (int)own.tone, (unsigned)own.strength);
    h += attr;
  }
  h += F("'>");
  return h;
}

String webShellAssets() {
  // The stylesheet is a route now, not 4 kB rebuilt on the internal heap for
  // every request. Keyed by firmware version so a cached copy can never
  // outlive the page it styles - see web_static.cpp.
  String h = F("<link rel='stylesheet' href='/app.css?v=");
  h += webStaticVersion();
  // In the head and without defer, so $, flash and post exist by the time a
  // page's own script runs at the end of the body.
  h += F("'><script src='/app.js?v=");
  h += webStaticVersion();
  // The two buttons of ask(), on every page: app.js is cached across
  // languages, so its own words stay English fallbacks.
  h += F("'></script><script>WS.yes=");
  h += jsStr(T(STR_CONFIRM));
  h += F(";WS.no=");
  h += jsStr(T(STR_CANCEL));
  h += F(";</script>");
  return h;
}

String webShellHead(const char *subtitle) {
  String h;
  h.reserve(680);   // the stylesheet is a route now, this is just the head
  h += webShellDocOpen();
  h += F("<head>"
      "<meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<link rel='icon' type='image/png' href='/favicon.png'>"
      "<link rel='apple-touch-icon' href='/apple-touch-icon.png'>"
      "<title>SpoolmanScale NG - ");
  h += subtitle;
  h += F("</title>");
  h += webShellAssets();
  h += F("</head><body><div class='wrap'>");
  return h;
}

// The address block sits in the header because it is the one thing people
// come to this page to read or to type, and it used to be a row halfway down
// the status list. Name large, IP small underneath - not either or, because
// some Android versions still will not resolve a .local name.
String webShellHeader() {
  String h;
  h += F("<div class='head'><div class='mark'>"
         "<img src='/logo.jpg' width='52' height='52' alt='SpoolmanScale NG'></div><div>"
         "<div class='wordmark'>SpoolmanScale <span>NG</span></div>"
         "</div>");

  if (wifi_ok) {
    char alt[48];
    deviceAltAddress(alt, sizeof(alt));
    h += F("<div class='addr'><b>");
    // deviceAltAddress() is empty exactly when the big line already carries
    // the bare IP, so the two never say the same thing twice.
    const String ip = wifiManagerLocalIP().toString();
    h += alt[0] ? deviceFqdn() : ip.c_str();
    h += F("</b><i>");
    h += alt;
    h += F("</i></div>");
  }
  h += F("</div>");
  return h;
}

// The tab of the open page, or of the page it is reached from.
static bool navTabActive(const WebPage &tab, const char *active) {
  if (strcmp(tab.path, active) == 0) return true;
  for (size_t i = 0; i < WEB_PAGE_COUNT; i++) {
    const WebPage &child = *WEB_PAGES[i];
    if (webPageNavParent(child) == &tab && strcmp(child.path, active) == 0) return true;
  }
  return false;
}

String webShellNav(const char *active) {
  String n = F("<div class='nav'>");
  // One strip built from the one table. There used to be two of these in two
  // files with two hand kept lists, and they disagreed about BamBuddy.
  // Class grp puts the group rule before a tab; the counter runs over hidden
  // pages too, so the rule falls where the group really changes.
  int group = 0;
  int last_shown_group = -1;
  for (size_t i = 0; i < WEB_PAGE_COUNT; i++) {
    const WebPage &p = *WEB_PAGES[i];
    if (webPageStartsNavGroup(p)) group++;
    if (webPageNavParent(p) || !webPageVisible(p)) continue;
    const bool new_group = last_shown_group >= 0 && group != last_shown_group;
    last_shown_group = group;
    n += F("<a class='");
    if (navTabActive(p, active)) n += F("on");
    if (new_group) n += F(" grp");
    n += String(F("' href='")) + p.path + "'>" + webPageLabel(p) + "</a>";
  }
  n += F("</div>");
  return n;
}

// Marks are inline rather than fetched. Ko-fi hands out a ready made button as
// an image from their CDN, and the scale often sits on a LAN with no route out
// - it would render as a broken image on exactly the button meant to collect
// goodwill, for the same reason there is no web font here.
//
// An external sprite plus <use> would be cacheable and much smaller, but the
// referenced document does not inherit the host page's currentColor in most
// browsers, and colour per button is the point.
//
// GitHub and Discord publish monochrome marks for this. Ko-fi and MakerWorld
// get a plain heart and a plain cube instead of a redrawn logo: it keeps the
// row uniform and sidesteps the question of whether a traced mark is the mark.
#define SVG_OPEN "<svg viewBox='0 0 24 24' aria-hidden='true' focusable='false'><path d='"
#define SVG_END  "'/></svg>"

String webShellLinks() {
  String h;
  h.reserve(1400);
  h += F(
    "<div class='links'>"
    "<a href='" REPO_URL "' target='_blank' rel='noopener'>"
    SVG_OPEN
    "M12 .5C5.37.5 0 5.87 0 12.5c0 5.3 3.44 9.8 8.21 11.39.6.11.82-.26.82-.58"
    "v-2.03c-3.34.73-4.04-1.61-4.04-1.61-.55-1.39-1.34-1.76-1.34-1.76-1.09-.75."
    "08-.73.08-.73 1.2.08 1.84 1.24 1.84 1.24 1.07 1.84 2.81 1.31 3.5 1 .11-.78."
    "42-1.31.76-1.61-2.67-.3-5.47-1.34-5.47-5.96 0-1.32.47-2.39 1.24-3.23-.12-."
    "31-.54-1.53.12-3.18 0 0 1.01-.32 3.3 1.23a11.5 11.5 0 016.01 0c2.29-1.55 "
    "3.3-1.23 3.3-1.23.66 1.65.24 2.87.12 3.18.77.84 1.24 1.91 1.24 3.23 0 4.63"
    "-2.81 5.65-5.49 5.95.43.37.82 1.1.82 2.22v3.29c0 .32.22.7.83.58A12.01 12.01"
    " 0 0024 12.5C24 5.87 18.63.5 12 .5z"
    SVG_END "GitHub</a>"

  );
  h += F("</div>");
  return h;
}

// Links and disclaimer close every page. They used to be a 2x2 block of
// saturated buttons directly under the logo, which put the loudest thing on
// the page where the eye lands first and pushed the content below the fold.
//
// All three backends are named whatever the active one is. This device is
// called SpoolmanScale, so naming only the active one would leave out the
// very name that could suggest an affiliation.
// Which sections the device is not serving, named, plus where the switches
// are. Read from the same table the tab strip reads, so it can never name a
// page the navigation disagrees about.
//
// It says something in both states on purpose. A reader who finds no Backend
// tab has no way to tell a missing feature from a shut switch, and the two
// writing gates are off by default - which is exactly how people ended up
// unable to enter their FilaMan credentials after flashing. A reader who
// finds everything open should still know the device is what decides that.
//
// A page left out because it does not apply to this device is not listed: it
// is absent, not switched off, and no switch would bring it back.
String webShellJsStrings() {
  String s = F("WS.ok=");
  s += jsStr(T(STR_W_SAVED));
  s += F(";WS.err=");
  s += jsStr(T(STR_W_ERROR));
  s += F(";");
  return s;
}

String webShellFoot() {
  return F("</div></body></html>");     // closes .wrap (GitHub link lives in Settings)
}

// Restart overlay. The device is unreachable while it boots, so the page has
// to say so and then find its own way back rather than leaving a dead tab.
//
// How long a boot takes is not a constant: an SD card adds roughly twenty
// seconds, so the page asks the device what it has before deciding what
// counts as too long. Guessing low would report a healthy boot as a failure.
String webShellRestartUi() {
  String h;
  h.reserve(2600);
  h += F("<style>"
         // The page's own ground, nearly opaque: the scrim follows the
         // palette. A browser without color-mix() keeps the solid ground.
         // Top and bottom follow the part of a backend's frame on screen,
         // like ask() (app.js).
         "#rbox{display:none;position:fixed;left:0;right:0;top:var(--vis-top,0px);"
         "bottom:var(--vis-bot,0px);background:var(--ground);"
         "background:color-mix(in srgb,var(--ground) 92%,transparent);z-index:99;"
         "align-items:center;justify-content:center}"
         "#rbox .rc{background:var(--surface);border:1px solid var(--line);border-radius:14px;"
         "padding:32px 40px;text-align:center;max-width:360px}"
         ".spin{width:44px;height:44px;margin:0 auto 18px;border:3px solid var(--line);"
         "border-top-color:var(--accent);border-radius:50%;animation:sp 1s linear infinite}"
         "@keyframes sp{to{transform:rotate(360deg)}}"
         "#rtitle{color:var(--ink);font-size:16px;font-weight:600;margin-bottom:8px}"
         "#rsec{color:var(--ink-3);font-size:13px;line-height:1.5}"
         "</style>"
         "<div id='rbox'><div class='rc'><div class='spin'></div>"
         "<div id='rtitle'>");
  h += T(STR_W_RESTARTING);
  h += F("</div><div id='rsec'>");
  h += T(STR_W_RESTART_WAIT);
  h += F("</div></div></div><script>"
         "const RT={ask:");
  h += jsStr(T(STR_W_RESTART_ASK));
  h += F(",go:");     h += jsStr(T(STR_W_RESTART));
  h += F(",wait:");   h += jsStr(T(STR_W_RESTART_WAIT));
  h += F(",sd:");     h += jsStr(T(STR_W_RESTART_SD));
  h += F(",still:");  h += jsStr(T(STR_W_RESTART_LONG));
  h += F(",gone:");   h += jsStr(T(STR_W_RESTART_GONE));
  h += F(",reload:"); h += jsStr(T(STR_W_RELOAD));
  h += F("};"
         "async function doRestart(){"
         "if(!await ask(RT.ask,RT.go,false,'pw'))return;"
         "let sd=false;"
         "try{sd=(await(await fetch('/status.json',{cache:'no-store'})).json()).sd}catch(e){}"
         "try{await fetch('/api/restart',{method:'POST'})}catch(e){}"
         "const box=document.getElementById('rbox'),m=document.getElementById('rsec');"
         "box.style.display='flex';"
         "const expect=sd?35:10,limit=180;let t=0;"
         "const iv=setInterval(async()=>{t++;"
         "if(t<2){m.textContent=RT.wait}"
         "else if(t<expect){m.textContent=RT.wait+' - '+t+'s'+(sd?RT.sd:'')}"
         "else if(t<limit){m.textContent=RT.still+' - '+t+'s'}"
         "else{clearInterval(iv);"
         "m.innerHTML=RT.gone+\" <a href='' style='color:var(--accent)'>\"+RT.reload+'</a>';return}"
         // The old server answers for a moment after the request, so give it a
         // beat before the first poll or we reload against the dying instance.
         "if(t<2)return;"
         "try{const r=await fetch('/status.json',{cache:'no-store'});"
         "if(r.ok){clearInterval(iv);(window.top||window).location.reload()}}catch(e){}"
         "},1000);}"
         "</script>");
  return h;
}
