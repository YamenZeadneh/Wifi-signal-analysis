#include <BLE.h>        // BLE library (core 4.0)
#include <WiFi.h>       // turns on the WiFi radio
#include <esp_wifi.h>   // promiscuous mode and CSI

BLEScan scanner;
int bestRssi;           // strongest BLE RSSI
String bestAddr;        // its address
String device_Name;     // its name, if advertised

const float RSSI_AT_1M = -59.0;       // assumed BLE value, calibrate it
const float WIFI_RSSI_AT_1M = -45.0;  // assumed WiFi value, calibrate it
const float PATH_LOSS_N = 2.5;        // used for BLE (BLE has no CSI)

// NEW: CSI-based limits for n (experimental, tune by measurement)
const float N_MIN = 2.2;       // flat channel, likely clear line of sight
const float N_MAX = 3.5;       // uneven channel, likely multipath
const float CV_LOW = 0.15;     // variation treated as "flat"
const float CV_HIGH = 0.50;    // variation treated as "very uneven"

const int MAX_WIFI = 64;
const int MAX_SAMPLES = 25;    // NEW: RSSI samples kept per device
struct WifiDevice {
  uint8_t mac[6];
  int rssi;                    // now the MEDIAN RSSI
  float csiAmp;                // mean CSI amplitude (debug only)
  float csiCv;                 // NEW: average variation across subcarriers
  int csiCount;                // NEW: number of CSI packets
  int8_t samples[MAX_SAMPLES]; // NEW: latest RSSI readings
  int sampleCount;             // NEW: total readings received
};
WifiDevice wifiDevices[MAX_WIFI];
volatile int wifiCount = 0;

// returns the table index of a MAC address, or -1
int findMac(const uint8_t *mac) {
  for (int i = 0; i < wifiCount; i++)
    if (memcmp(wifiDevices[i].mac, mac, 6) == 0) return i;
  return -1;
}

// called for every captured WiFi packet
void onPacket(void *buf, wifi_promiscuous_pkt_type_t type) {
  if (type != WIFI_PKT_MGMT && type != WIFI_PKT_DATA) return;
  wifi_promiscuous_pkt_t *pkt = (wifi_promiscuous_pkt_t *)buf;
  const uint8_t *p = pkt->payload;

  // skip routers: beacons, probe responses, data coming from an AP
  if (p[0] == 0x80 || p[0] == 0x50) return;
  if (type == WIFI_PKT_DATA && (p[1] & 0x02)) return;

  const uint8_t *mac = p + 10;          // transmitter address
  int i = findMac(mac);
  if (i < 0) {                          // new device
    if (wifiCount >= MAX_WIFI) return;
    i = wifiCount;
    wifiDevices[i] = {};                // clear the entry
    memcpy(wifiDevices[i].mac, mac, 6);
    wifiCount = i + 1;
  }
  // store the reading in a circular buffer
  WifiDevice &d = wifiDevices[i];
  d.samples[d.sampleCount % MAX_SAMPLES] = pkt->rx_ctrl.rssi;
  d.sampleCount++;
}

// called when CSI arrives for a packet
void onCsi(void *ctx, wifi_csi_info_t *info) {
  int i = findMac(info->mac);
  if (i < 0) return;
  int start = info->first_word_invalid ? 4 : 0;  // first 4 bytes may be bad
  int end = min((int)info->len, 128);            // LLTF part only
  float sum = 0, sumSq = 0;
  int n = 0;
  for (int k = start; k + 1 < end; k += 2) {
    float im = info->buf[k], re = info->buf[k + 1];
    float amp = sqrtf(im * im + re * re);
    if (amp == 0) continue;                      // skip empty subcarriers
    sum += amp;
    sumSq += amp * amp;
    n++;
  }
  if (n < 2) return;
  float mean = sum / n;
  // coefficient of variation = std / mean (does not depend on gain)
  float cv = sqrtf(fmaxf(sumSq / n - mean * mean, 0)) / mean;
  WifiDevice &d = wifiDevices[i];
  d.csiCount++;
  d.csiAmp += (mean - d.csiAmp) / d.csiCount;    // running average
  d.csiCv += (cv - d.csiCv) / d.csiCount;
}

// NEW: median of the stored readings, ignores sudden spikes
int medianRssi(const WifiDevice &d) {
  int n = min(d.sampleCount, MAX_SAMPLES);
  int8_t s[MAX_SAMPLES];
  memcpy(s, d.samples, n);
  for (int a = 1; a < n; a++)                    // insertion sort
    for (int b = a; b > 0 && s[b] < s[b - 1]; b--) {
      int8_t t = s[b]; s[b] = s[b - 1]; s[b - 1] = t;
    }
  return s[n / 2];
}

// NEW: map CSI variation to a path loss exponent
float pathLossFromCsi(const WifiDevice &d) {
  if (d.csiCount == 0) return PATH_LOSS_N;       // no CSI, use default
  float x = constrain((d.csiCv - CV_LOW) / (CV_HIGH - CV_LOW), 0.0f, 1.0f);
  return N_MIN + x * (N_MAX - N_MIN);
}

// estimated distance in meters
float estimateDistance(int rssi, float at1m, float n) {
  return pow(10.0, (at1m - rssi) / (10.0 * n));
}

void scanBle() {
  bestRssi = -127;
  bestAddr = "";
  device_Name = "";
  BLEScan::Results results = scanner.startBlocking(1000);
  for (const BLEAdvertisedDevice &device : results) {
    if (device.getRSSI() > bestRssi) {
      bestRssi = device.getRSSI();
      bestAddr = device.getAddress().toString();
      device_Name = device.getName();
    }
  }
  Serial.printf("BLE devices: %u\n", (unsigned)results.size());
  if (bestAddr.length() > 0)
    Serial.printf("  Nearest: %s %s  RSSI: %d  ~%.1f m\n",
                  bestAddr.c_str(), device_Name.c_str(), bestRssi,
                  estimateDistance(bestRssi, RSSI_AT_1M, PATH_LOSS_N));
  scanner.clearResults();
}

void scanWifi() {
  wifiCount = 0;                         // fresh table each cycle
  esp_wifi_set_promiscuous(true);
  for (int ch = 1; ch <= 13; ch++) {     // hop through the channels
    esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
    delay(150);
  }
  esp_wifi_set_promiscuous(false);       // stop before reading the table
  delay(20);

  Serial.printf("WiFi devices: %d\n", wifiCount);
  int best = -1;
  for (int i = 0; i < wifiCount; i++) {
    wifiDevices[i].rssi = medianRssi(wifiDevices[i]);
    if (best < 0 || wifiDevices[i].rssi > wifiDevices[best].rssi) best = i;
  }

  if (best >= 0) {
    WifiDevice &d = wifiDevices[best];
    float n = pathLossFromCsi(d);
    Serial.printf("  Nearest: %02x:%02x:%02x:%02x:%02x:%02x  RSSI: %d  ~%.1f m\n",
                  d.mac[0], d.mac[1], d.mac[2], d.mac[3], d.mac[4], d.mac[5],
                  d.rssi, estimateDistance(d.rssi, WIFI_RSSI_AT_1M, n));
    Serial.printf("  CSI packets: %d  amp: %.1f  cv: %.2f  n: %.2f\n",
                  d.csiCount, d.csiAmp, d.csiCv, n);
  }
}

void setup() {
  Serial.begin(300);

  BTStatus status = BLE.begin("");
  if (!status) {
    Serial.printf("BLE failed: %s\n", status.toString());
    while (true) delay(1000);
  }
  scanner = BLE.getScan();
  scanner.setActiveScan(true);           // needed for some device names
  scanner.setInterval(100);
  scanner.setWindow(99);

  WiFi.mode(WIFI_STA);                   // radio on, no connection

  wifi_promiscuous_filter_t filter = {};
  filter.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA;
  esp_wifi_set_promiscuous_filter(&filter);
  esp_wifi_set_promiscuous_rx_cb(onPacket);

  wifi_csi_config_t csi = {};            // CSI settings for the original ESP32
  csi.lltf_en = true;
  csi.htltf_en = true;
  csi.stbc_htltf2_en = true;
  csi.ltf_merge_en = true;
  csi.channel_filter_en = true;
  esp_wifi_set_csi_config(&csi);
  esp_wifi_set_csi_rx_cb(onCsi, NULL);
  esp_wifi_set_csi(true);
}

void loop() {
  scanBle();
  scanWifi();
  Serial.println();
}