#include "wifi_manager.h"

#include <WiFi.h>
#include <esp_netif.h>
#include <lwip/ip6_addr.h>

#include "app/app_state.h"
#include "hardware/sd_logger.h"
#include "services/prefs_store.h"

#include "services/device_name.h"
#include "services/mdns_service.h"

// The name the DHCP client sends, so the router lists the scale by name
// instead of as "esp32s3-XXXXXX". Core 3 only stores it here and hands it to
// the station's netif when mode() switches the station on
// (WiFiGenericClass::mode()); a mode() that finds the station on already
// leaves the netif alone. Set after mode() on a cold start, the first DHCP
// request still carried the default. So it goes in before every mode() below
// that can switch the station on.
static void stageHostname() {
  WiFi.setHostname(deviceLabel());
}

void wifiManagerPrepareScan() {
  mdnsStop();
  WiFi.disconnect(true);
  delay(100);
  stageHostname();
  WiFi.mode(WIFI_STA);
  delay(100);
}

int wifiManagerScanNetworks() {
  return WiFi.scanNetworks();
}

bool wifiManagerStartScanAsync() {
  return WiFi.scanNetworks(true) == WIFI_SCAN_RUNNING;
}

int wifiManagerScanPoll() {
  return WiFi.scanComplete();
}

String wifiManagerScannedSSID(int index) {
  return WiFi.SSID(index);
}

int wifiManagerScannedRSSI(int index) {
  return WiFi.RSSI(index);
}

// Entries the RSSI sort covers. Networks beyond this stay in scan order, which
// only matters in places dense enough to see more than this many at once.
#define WIFI_MANAGER_SORT_MAX 64

int wifiManagerScanSorted(WifiScanEntry *out, int max) {
  const int n = WiFi.scanNetworks();
  if (n <= 0) {
    WiFi.scanDelete();
    return n;
  }
  return wifiManagerReadSorted(n, out, max);
}

int wifiManagerReadSorted(int n, WifiScanEntry *out, int max) {
  // Sorting an index array leaves the scan results where the accessors
  // expect them.
  const int sort_n = n < WIFI_MANAGER_SORT_MAX ? n : WIFI_MANAGER_SORT_MAX;
  int idx[WIFI_MANAGER_SORT_MAX];
  for (int i = 0; i < sort_n; i++) idx[i] = i;
  for (int i = 0; i < sort_n - 1; i++) {
    for (int j = 0; j < sort_n - i - 1; j++) {
      if (WiFi.RSSI(idx[j]) < WiFi.RSSI(idx[j + 1])) {
        const int tmp = idx[j]; idx[j] = idx[j + 1]; idx[j + 1] = tmp;
      }
    }
  }

  int count = 0;
  for (int k = 0; k < sort_n && count < max; k++) {
    const String ssid = WiFi.SSID(idx[k]);
    if (ssid.length() == 0 || ssid.length() >= sizeof(out[0].ssid)) continue;
    bool seen = false;
    for (int s = 0; s < count && !seen; s++) seen = (strcmp(out[s].ssid, ssid.c_str()) == 0);
    if (seen) continue;
    strcpy(out[count].ssid, ssid.c_str());
    out[count].rssi = WiFi.RSSI(idx[k]);
    out[count].open = (WiFi.encryptionType(idx[k]) == WIFI_AUTH_OPEN);
    count++;
  }
  WiFi.scanDelete();
  return count;
}

void wifiManagerClearScan() {
  WiFi.scanDelete();
}

bool wifiManagerStartAp(const char* ssid, const char* password, IPAddress ip, IPAddress netmask) {
  mdnsStop();
  if (!WiFi.mode(WIFI_AP)) return false;
  if (!WiFi.softAP(ssid, password)) return false;
  // The scale is its own gateway: a phone only looks for a captive portal on
  // a network that claims a route out.
  return WiFi.softAPConfig(ip, ip, netmask);
}

void wifiManagerStopAp() {
  WiFi.softAPdisconnect(true);
  stageHostname();
  WiFi.mode(WIFI_STA);
}

// Written from the WiFi event task, read from the loop. One byte, so no lock.
static volatile uint8_t s_last_disconnect_reason = 0;

static void onStaDisconnected(arduino_event_id_t event, arduino_event_info_t info) {
  (void)event;
  s_last_disconnect_reason = info.wifi_sta_disconnected.reason;
}

// Addresses handed out so far, written from the same task. One writer and a
// single word, so no lock either.
static volatile uint32_t s_got_ip_count = 0;

// IPv4 DNS from DHCP (or the static DNS the user set). With IPv6 enabled,
// router advertisements (RDNSS) and stateless DHCPv6 write IPv6 DNS servers
// into the same slots and can replace these. Kept so the IPv4 servers can be
// put back as the primary ones.
static IPAddress s_v4_dns1;
static IPAddress s_v4_dns2;
static volatile bool s_v4_dns_known = false;

static void onStaGotIp(arduino_event_id_t event, arduino_event_info_t info) {
  (void)event;
  (void)info;
  s_got_ip_count = s_got_ip_count + 1;
  IPAddress d1 = WiFi.dnsIP(0);
  IPAddress d2 = WiFi.dnsIP(1);
  if (d1.type() == IPv4 && (uint32_t)d1 != 0) {
    s_v4_dns1 = d1;
    s_v4_dns2 = (d2.type() == IPv4) ? d2 : IPAddress();
    s_v4_dns_known = true;
  }
}

// Static IPv4 fallback state: if static config does not yield a connected
// link within 60 s, fall back to DHCP for this session so the user cannot
// lock themselves out.
static bool          s_dhcp_fallback_active = false;
static unsigned long s_static_armed_ms      = 0;
static bool          s_net_reapply_pending  = false;
static unsigned long s_net_reapply_at_ms    = 0;

void wifiManagerBegin(const char* ssid, const char* password,
                      int32_t channel, const uint8_t* bssid) {
  static bool event_registered = false;
  if (!event_registered) {
    WiFi.onEvent(onStaDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.onEvent(onStaGotIp, ARDUINO_EVENT_WIFI_STA_GOT_IP);
    event_registered = true;
  }
  stageHostname();
  WiFi.mode(WIFI_STA);
  // The core's default is a fast scan, which joins the first access point it
  // hears on the SSID and never sorts by signal. With several access points
  // on one SSID that could be the weakest in the house, every time: a report
  // on 28.09.2026 had a scale retry the same dying one for 40 minutes. The
  // full scan costs a second or two per connect, in the background. The core
  // keeps the setting for its own reconnects, so boot, the watchdog and a
  // dropped link all get it from here.
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  // Modem sleep off. The loop serves every web request itself, and on core 3
  // a sleeping radio made each one crawl: /api/logs took 0.1 to 2.9 s instead
  // of 0.07 s, the log page's poll 0.7 s, and the UI stood still meanwhile.
  // Ping 76 ms -> 7 ms. Core 2 slept too and still answered in 0.1 s.
  // Bluetooth, once it runs next to WiFi, needs modem sleep back on for as
  // long as it is up (ESP-IDF coexistence).
  WiFi.setSleep(false);
#endif
  WiFi.enableIPv6();
  WifiNetConfig net{};
  wifiNetConfigLoad(&net);
  if (!net.dhcp && !s_dhcp_fallback_active && wifiNetConfigValidate(net, nullptr)) {
    IPAddress ip, mask, gw, d1, d2;
    ip.fromString(net.ip);
    mask.fromString(net.mask);
    if (net.gw[0])   gw.fromString(net.gw);
    if (net.dns1[0]) d1.fromString(net.dns1);
    if (net.dns2[0]) d2.fromString(net.dns2);
    WiFi.config(ip, gw, mask, d1, d2);
    s_static_armed_ms = millis() ? millis() : 1;
    logSDf("WiFi: static IPv4 %s mask %s gw %s", net.ip, net.mask, net.gw[0] ? net.gw : "-");
  } else {
    WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);
    s_static_armed_ms = 0;
  }
  WiFi.begin(ssid, password, channel, bssid);
}

uint8_t wifiManagerLastDisconnectReason() {
  return s_last_disconnect_reason;
}

const char* wifiManagerReasonName(uint8_t reason) {
  if (!reason) return "none";
  return WiFi.STA.disconnectReasonName((wifi_err_reason_t)reason);
}

void wifiManagerBssidStr(const uint8_t* bssid, char* out, size_t len) {
  if (!bssid) {
    snprintf(out, len, "?");
    return;
  }
  snprintf(out, len, "%02x:%02x:%02x:%02x:%02x:%02x",
           bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
}

void wifiManagerLinkLine(char* out, size_t len) {
  char b[18];
  wifiManagerBssidStr(WiFi.BSSID(), b, sizeof(b));
  snprintf(out, len, "%s ch %d, %d dBm", b, (int)WiFi.channel(), (int)WiFi.RSSI());
}

bool wifiManagerStartSsidScan(const char* ssid, uint32_t ms_per_chan) {
  return WiFi.scanNetworks(true, false, false, ms_per_chan, 0, ssid) == WIFI_SCAN_RUNNING;
}

const uint8_t* wifiManagerScannedBSSID(int index) {
  return WiFi.BSSID(index);
}

int wifiManagerScannedChannel(int index) {
  return WiFi.channel(index);
}

bool wifiManagerConnect(const char* ssid, const char* password, int attempts, uint32_t interval_ms) {
  const uint32_t ip_before = wifiManagerGotIpCount();
  wifiManagerBegin(ssid, password);
  for (int i = 0; i < attempts; i++) {
    delay(interval_ms);
    if (wifiManagerLinkUpSince(ip_before)) return true;
  }
  return false;
}

void wifiManagerStopConnect() {
  WiFi.disconnect();
}

uint32_t wifiManagerGotIpCount() {
  return s_got_ip_count;
}

bool wifiManagerLinkUpSince(uint32_t got_ip_count) {
  return WiFi.status() == WL_CONNECTED && s_got_ip_count != got_ip_count;
}

bool wifiManagerIsConnected() {
  return WiFi.status() == WL_CONNECTED;
}

IPAddress wifiManagerLocalIP() {
  return WiFi.localIP();
}

IPAddress wifiManagerGatewayIP() {
  return WiFi.gatewayIP();
}

IPAddress wifiManagerDNSIP() {
  return WiFi.dnsIP();
}

int wifiManagerRSSI() {
  return WiFi.RSSI();
}

void wifiManagerCurrentSsid(char* out, size_t len) {
  if (!out || len == 0) return;
  if (WiFi.status() != WL_CONNECTED) { out[0] = '\0'; return; }
  snprintf(out, len, "%s", WiFi.SSID().c_str());
}

String wifiManagerMacAddress() {
  return WiFi.macAddress();
}

const char* wifiManagerDeviceId() {
  static char id[20] = "";
  if (!id[0]) {
    // Mirrors the "sb-<mac>" of BamBuddy's own daemon so the two are
    // recognisable side by side in a device list.
    uint64_t mac = ESP.getEfuseMac();
    uint8_t b[6];
    for (int i = 0; i < 6; i++) b[i] = (uint8_t)(mac >> (8 * i));
    snprintf(id, sizeof(id), "ssc-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5]);
  }
  return id;
}

static bool isValidSubnetMask(const IPAddress &m) {
  const uint32_t v = ((uint32_t)m[0] << 24) | ((uint32_t)m[1] << 16) |
                     ((uint32_t)m[2] << 8)  | (uint32_t)m[3];
  if (v == 0 || v == 0xFFFFFFFFu) return false;
  const uint32_t inv = ~v;
  return (inv & (inv + 1u)) == 0;
}

void wifiNetConfigLoad(WifiNetConfig *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->dhcp = prefsGetBool("net_dhcp", true);
  snprintf(out->ip,   sizeof(out->ip),   "%s", prefsGetString("net_ip",   "").c_str());
  snprintf(out->mask, sizeof(out->mask), "%s", prefsGetString("net_mask", "").c_str());
  snprintf(out->gw,   sizeof(out->gw),   "%s", prefsGetString("net_gw",   "").c_str());
  snprintf(out->dns1, sizeof(out->dns1), "%s", prefsGetString("net_dns1", "").c_str());
  snprintf(out->dns2, sizeof(out->dns2), "%s", prefsGetString("net_dns2", "").c_str());
}

bool wifiNetConfigValidate(const WifiNetConfig &cfg, String *err) {
  if (cfg.dhcp) return true;
  IPAddress ip, mask, gw, d1, d2;
  if (!cfg.ip[0] || !ip.fromString(cfg.ip) || ip == IPAddress(0, 0, 0, 0)) {
    if (err) *err = "Invalid IPv4 address";
    return false;
  }
  if (!cfg.mask[0] || !mask.fromString(cfg.mask) || !isValidSubnetMask(mask)) {
    if (err) *err = "Invalid subnet mask";
    return false;
  }
  if (cfg.gw[0]) {
    if (!gw.fromString(cfg.gw) || gw == IPAddress(0, 0, 0, 0)) {
      if (err) *err = "Invalid gateway address";
      return false;
    }
    const uint32_t ip_u = ((uint32_t)ip[0] << 24) | ((uint32_t)ip[1] << 16) | ((uint32_t)ip[2] << 8) | ip[3];
    const uint32_t mk_u = ((uint32_t)mask[0] << 24) | ((uint32_t)mask[1] << 16) | ((uint32_t)mask[2] << 8) | mask[3];
    const uint32_t gw_u = ((uint32_t)gw[0] << 24) | ((uint32_t)gw[1] << 16) | ((uint32_t)gw[2] << 8) | gw[3];
    if ((ip_u & mk_u) != (gw_u & mk_u)) {
      if (err) *err = "Gateway is not in the same subnet";
      return false;
    }
  }
  if (cfg.dns1[0] && !d1.fromString(cfg.dns1)) {
    if (err) *err = "Invalid DNS 1 address";
    return false;
  }
  if (cfg.dns2[0] && !d2.fromString(cfg.dns2)) {
    if (err) *err = "Invalid DNS 2 address";
    return false;
  }
  return true;
}

bool wifiNetConfigSave(const WifiNetConfig &cfg, String *err) {
  if (!wifiNetConfigValidate(cfg, err)) return false;
  prefsPutBool("net_dhcp", cfg.dhcp);
  prefsPutString("net_ip",   cfg.ip);
  prefsPutString("net_mask", cfg.mask);
  prefsPutString("net_gw",   cfg.gw);
  prefsPutString("net_dns1", cfg.dns1);
  prefsPutString("net_dns2", cfg.dns2);
  s_dhcp_fallback_active = false;
  return true;
}

bool wifiNetDhcpFallbackActive() {
  return s_dhcp_fallback_active;
}

void wifiManagerApplyNetConfig() {
  s_net_reapply_pending = true;
  s_net_reapply_at_ms   = millis() + 450UL;
}

// Router advertisements can replace the DHCPv4 DNS servers with IPv6 ones.
// Keep the IPv4 servers (DHCP or the static DNS) as the ones queries use.
static void keepIpv4DnsPrimary() {
  if (!s_v4_dns_known || WiFi.status() != WL_CONNECTED) return;
  IPAddress cur = WiFi.dnsIP(0);
  if (cur.type() == IPv4 && (uint32_t)cur != 0) {
    if (cur != s_v4_dns1) {
      s_v4_dns1 = cur;
      IPAddress d2 = WiFi.dnsIP(1);
      if (d2.type() == IPv4) s_v4_dns2 = d2;
    }
    return;
  }
  // Through esp-netif, which runs the change on the TCP/IP thread.
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (netif) {
    esp_netif_dns_info_t d1 = {};
    d1.ip.type = ESP_IPADDR_TYPE_V4;
    d1.ip.u_addr.ip4.addr = (uint32_t)s_v4_dns1;
    esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &d1);
    if ((uint32_t)s_v4_dns2 != 0) {
      esp_netif_dns_info_t d2 = {};
      d2.ip.type = ESP_IPADDR_TYPE_V4;
      d2.ip.u_addr.ip4.addr = (uint32_t)s_v4_dns2;
      esp_netif_set_dns_info(netif, ESP_NETIF_DNS_BACKUP, &d2);
    }
  }
  static bool logged = false;
  if (!logged) {
    logged = true;
    logSDf("WiFi: DNS server was %s, restored IPv4 DNS %s", cur.toString().c_str(), s_v4_dns1.toString().c_str());
  }
}

void wifiManagerStaticFallbackTick() {
  keepIpv4DnsPrimary();
  if (s_net_reapply_pending && (long)(millis() - s_net_reapply_at_ms) >= 0) {
    s_net_reapply_pending = false;
    if (cfg_wifi_ssid[0]) {
      logSD("WiFi: applying updated IPv4 network configuration");
      WiFi.disconnect(false);
      delay(80);
      wifiManagerBegin(cfg_wifi_ssid, cfg_wifi_password);
    }
    return;
  }
  if (s_static_armed_ms == 0 || s_dhcp_fallback_active) return;
  if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
    s_static_armed_ms = 0;
    return;
  }
  if (millis() - s_static_armed_ms >= 60000UL) {
    s_static_armed_ms = 0;
    s_dhcp_fallback_active = true;
    logSD("WiFi: static IPv4 failed within 60 s - falling back to DHCP for this session");
    Serial.println("WiFi: static IPv4 failed within 60 s - falling back to DHCP for this session");
    if (cfg_wifi_ssid[0]) {
      WiFi.disconnect(false);
      delay(80);
      wifiManagerBegin(cfg_wifi_ssid, cfg_wifi_password);
    }
  }
}

IPAddress wifiManagerSubnetMask() {
  return WiFi.subnetMask();
}

IPAddress wifiManagerDNS2IP() {
  return WiFi.dnsIP(1);
}

String wifiManagerIPv6Addresses() {
  String out;
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (!netif) return out;
  esp_ip6_addr_t addrs[LWIP_IPV6_NUM_ADDRESSES];
  const int n = esp_netif_get_all_ip6(netif, addrs);
  for (int i = 0; i < n; i++) {
    char buf[48];
    snprintf(buf, sizeof(buf), IPV6STR, IPV62STR(addrs[i]));
    if (out.length()) out += ", ";
    out += buf;
  }
  return out;
}
