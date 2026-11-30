// SPDX-License-Identifier: MIT
// BME280_Web - https://github.com/YOUR_NAME/BME280_Web
// MH-ET LIVE (ESP32 MiniKit) + BME280 / BMP280
// 環境モニター Webサーバー(履歴グラフ + CSV出力つき)
//
// 配線: VCC->3V3, GND->GND, SDA->GPIO21, SCL->GPIO22
// ライブラリ: Adafruit BME280 Library, Adafruit BMP280 Library, Adafruit Unified Sensor
//
// 履歴はESP32のRAMに保存します(リセット・電源断で消えます)。

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Wire.h>
#include <time.h>
#include <Adafruit_BME280.h>
#include <Adafruit_BMP280.h>

// ===== 基本設定 =====
const char* WIFI_SSID = "YOUR_SSID";
const char* WIFI_PASS = "YOUR_PASSWORD";
const char* HOST_NAME = "esp32-env";   // http://esp32-env.local/
const int   PIN_SDA   = 21;
const int   PIN_SCL   = 22;
const unsigned long READ_INTERVAL_MS = 2000;   // 現在値の更新間隔

// ===== 履歴設定 =====
// 記録点数 = RECORD_HOURS * 3600 / RECORD_INTERVAL_SEC (1点 12バイト)
//   60秒 x 24時間  = 1440点 (約17KB)  ← 初期値
//  300秒 x 168時間 = 2016点 (約24KB)  (7日)
//  600秒 x 720時間 = 4320点 (約52KB)  (30日)
const uint32_t RECORD_INTERVAL_SEC = 60;   // 記録間隔(秒)
const uint32_t RECORD_HOURS        = 24;   // 保持時間(時間)
const uint32_t HISTORY_SIZE = RECORD_HOURS * 3600UL / RECORD_INTERVAL_SEC;
static_assert(HISTORY_SIZE >= 2 && HISTORY_SIZE <= 5000,
              "履歴点数は2〜5000の範囲にしてください");

// ===== 時刻設定(日本時間) =====
const long GMT_OFFSET_SEC = 9 * 3600;

WebServer server(80);
Adafruit_BME280 bme;
Adafruit_BMP280 bmp;

enum SensorType { NONE, IS_BME280, IS_BMP280 };
SensorType sensorType = NONE;

float temperature = NAN;
float humidity    = NAN;   // BMP280 の場合は NAN
float pressure    = NAN;   // hPa
unsigned long lastRead   = 0;
unsigned long lastRecord = 0;
bool recordedOnce = false;

// ----- 履歴(リングバッファ) -----
struct Sample {
  uint32_t ts;     // UNIX時刻(時刻未同期なら0)
  int16_t  t100;   // 温度 x100
  uint16_t h100;   // 湿度 x100 (0xFFFF = なし)
  uint16_t p10;    // 気圧 x10 (hPa)
};
Sample   history[HISTORY_SIZE];
uint32_t histHead  = 0;   // 次に書き込む位置
uint32_t histCount = 0;   // 現在の保持点数

const Sample& getSample(uint32_t i) {   // i=0 が最古
  return history[(histHead + HISTORY_SIZE - histCount + i) % HISTORY_SIZE];
}

bool recordSample() {
  if (isnan(temperature) || isnan(pressure)) return false;
  Sample& s = history[histHead];
  time_t now = time(nullptr);
  s.ts   = (now > 1700000000) ? (uint32_t)now : 0;
  s.t100 = (int16_t)lroundf(temperature * 100.0f);
  s.h100 = isnan(humidity) ? 0xFFFF : (uint16_t)lroundf(humidity * 100.0f);
  s.p10  = (uint16_t)lroundf(pressure * 10.0f);
  histHead = (histHead + 1) % HISTORY_SIZE;
  if (histCount < HISTORY_SIZE) histCount++;
  return true;
}

// ----- Webページ -----
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ESP32 環境モニター</title>
<style>
  body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:16px;text-align:center}
  h1{font-size:1.2rem;margin:8px 0 16px}
  .grid{display:flex;flex-wrap:wrap;gap:12px;justify-content:center}
  .card{background:#1e293b;border-radius:12px;padding:16px 24px;min-width:160px}
  .label{font-size:.85rem;color:#94a3b8}
  .value{font-size:2.2rem;font-weight:bold;margin-top:4px}
  .unit{font-size:1rem;color:#94a3b8;margin-left:4px}
  #status,#info{margin-top:12px;font-size:.8rem;color:#64748b}
  .tools{margin:20px 0 4px;display:flex;gap:12px;justify-content:center;align-items:center;flex-wrap:wrap}
  select,a.btn{background:#1e293b;color:#e2e8f0;border:1px solid #334155;border-radius:8px;padding:8px 14px;font-size:.9rem;text-decoration:none}
  .charts{max-width:900px;margin:0 auto}
  .ctitle{text-align:left;font-size:.9rem;color:#94a3b8;margin:16px 0 4px}
  canvas{display:block;width:100%;height:180px;background:#1e293b;border-radius:12px}
</style>
</head>
<body>
<h1>ESP32 環境モニター <span id="sensor"></span></h1>
<div class="grid">
  <div class="card"><div class="label">温度</div><div class="value"><span id="t">--</span><span class="unit">°C</span></div></div>
  <div class="card"><div class="label">湿度</div><div class="value"><span id="h">--</span><span class="unit">%</span></div></div>
  <div class="card"><div class="label">気圧</div><div class="value"><span id="p">--</span><span class="unit">hPa</span></div></div>
</div>
<div id="status">接続中...</div>

<div class="tools">
  <label>表示期間
    <select id="range">
      <option value="1">1時間</option>
      <option value="6">6時間</option>
      <option value="12">12時間</option>
      <option value="24" selected>24時間</option>
      <option value="0">すべて</option>
    </select>
  </label>
  <a class="btn" href="/history.csv" download>CSVダウンロード</a>
</div>
<div id="info"></div>

<div class="charts">
  <div class="ctitle">温度 (°C)</div><canvas id="ct"></canvas>
  <div class="ctitle">湿度 (%)</div><canvas id="ch"></canvas>
  <div class="ctitle">気圧 (hPa)</div><canvas id="cp"></canvas>
</div>

<script>
let H = null;
const COLORS = {t:'#f87171', h:'#60a5fa', p:'#34d399'};

async function update(){
  try{
    const r = await fetch('/api');
    const d = await r.json();
    document.getElementById('sensor').textContent = '(' + d.sensor + ')';
    document.getElementById('t').textContent = d.temperature.toFixed(1);
    document.getElementById('h').textContent = d.humidity === null ? 'N/A' : d.humidity.toFixed(1);
    document.getElementById('p').textContent = d.pressure.toFixed(1);
    document.getElementById('status').textContent = '最終更新: ' + new Date().toLocaleTimeString();
  }catch(e){
    document.getElementById('status').textContent = '取得エラー';
  }
}

function fmtTime(ms){
  const d = new Date(ms);
  return String(d.getHours()).padStart(2,'0') + ':' + String(d.getMinutes()).padStart(2,'0');
}

function drawChart(id, vals, ts, interval, color, digits){
  const c = document.getElementById(id);
  const dpr = window.devicePixelRatio || 1;
  const w = c.clientWidth, h = c.clientHeight;
  c.width = w * dpr; c.height = h * dpr;
  const g = c.getContext('2d');
  g.scale(dpr, dpr);
  g.clearRect(0, 0, w, h);
  const L = 52, R = 22, T = 12, B = 26;
  const pw = w - L - R, ph = h - T - B;
  const n = vals.length;
  const valid = vals.filter(v => v !== null);
  g.font = '12px sans-serif';
  if (n < 2 || valid.length === 0){
    g.fillStyle = '#64748b';
    g.textAlign = 'left'; g.textBaseline = 'middle';
    g.fillText(valid.length === 0 && n >= 2 ? 'データなし' : 'データ蓄積中...', L + 10, h / 2);
    return;
  }
  let mn = Math.min(...valid), mx = Math.max(...valid);
  if (mx - mn < 0.5){ const m = (mx + mn) / 2; mn = m - 0.25; mx = m + 0.25; }
  const pad = (mx - mn) * 0.1; mn -= pad; mx += pad;
  const X = i => L + pw * i / (n - 1);
  const Y = v => T + ph * (1 - (v - mn) / (mx - mn));

  g.strokeStyle = '#334155'; g.fillStyle = '#94a3b8'; g.lineWidth = 1;
  g.textAlign = 'right'; g.textBaseline = 'middle';
  for (let k = 0; k <= 4; k++){
    const v = mn + (mx - mn) * k / 4, y = Y(v);
    g.beginPath(); g.moveTo(L, y); g.lineTo(w - R, y); g.stroke();
    g.fillText(v.toFixed(digits), L - 6, y);
  }
  g.textAlign = 'center'; g.textBaseline = 'top';
  for (let k = 0; k <= 4; k++){
    const i = Math.round((n - 1) * k / 4);
    const label = ts[i] > 1700000000 ? fmtTime(ts[i] * 1000)
                                     : '-' + Math.round((n - 1 - i) * interval / 60) + '分';
    g.fillText(label, X(i), h - B + 8);
  }
  g.strokeStyle = color; g.lineWidth = 2; g.beginPath();
  let started = false;
  for (let i = 0; i < n; i++){
    if (vals[i] === null){ started = false; continue; }
    const x = X(i), y = Y(vals[i]);
    if (!started){ g.moveTo(x, y); started = true; } else g.lineTo(x, y);
  }
  g.stroke();
}

function render(){
  if (!H) return;
  const hours = parseInt(document.getElementById('range').value);
  const want = hours === 0 ? H.count : Math.floor(hours * 3600 / H.interval);
  const cnt = Math.min(want, H.count);
  const s = H.count - cnt;
  const ts = H.ts.slice(s);
  drawChart('ct', H.t.slice(s), ts, H.interval, COLORS.t, 1);
  drawChart('ch', H.h.slice(s), ts, H.interval, COLORS.h, 1);
  drawChart('cp', H.p.slice(s), ts, H.interval, COLORS.p, 1);
  document.getElementById('info').textContent =
    '記録間隔 ' + H.interval + '秒 / 表示 ' + cnt + '点 / 保持 ' + H.count + '/' + H.capacity + '点';
}

async function loadHistory(){
  try{
    const r = await fetch('/history');
    H = await r.json();
    render();
  }catch(e){}
}

document.getElementById('range').addEventListener('change', render);
window.addEventListener('resize', render);
update(); loadHistory();
setInterval(update, 2000);
setInterval(loadHistory, 30000);
</script>
</body>
</html>
)rawliteral";

// ----- ハンドラ -----
void handleRoot() {
  server.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
}

void handleApi() {
  String json = "{";
  json += "\"sensor\":\"";
  json += (sensorType == IS_BME280) ? "BME280" : (sensorType == IS_BMP280 ? "BMP280" : "NONE");
  json += "\",\"temperature\":" + String(isnan(temperature) ? 0.0f : temperature, 2);
  json += ",\"humidity\":" + (isnan(humidity) ? String("null") : String(humidity, 2));
  json += ",\"pressure\":" + String(isnan(pressure) ? 0.0f : pressure, 2);
  json += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

// kind: 0=ts, 1=温度, 2=湿度, 3=気圧
void appendArray(String& buf, const char* key, uint8_t kind) {
  buf += "\"";
  buf += key;
  buf += "\":[";
  for (uint32_t i = 0; i < histCount; i++) {
    const Sample& s = getSample(i);
    if (i) buf += ',';
    switch (kind) {
      case 0: buf += String((unsigned long)s.ts); break;
      case 1: buf += String(s.t100 / 100.0f, 2); break;
      case 2: buf += (s.h100 == 0xFFFF) ? String("null") : String(s.h100 / 100.0f, 2); break;
      case 3: buf += String(s.p10 / 10.0f, 1); break;
    }
    if (buf.length() > 1000) {
      server.sendContent(buf);
      buf = "";
    }
  }
  buf += "]";
}

void handleHistory() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", "");
  String buf;
  buf.reserve(1200);
  buf = "{\"interval\":" + String((unsigned long)RECORD_INTERVAL_SEC);
  buf += ",\"capacity\":" + String((unsigned long)HISTORY_SIZE);
  buf += ",\"count\":" + String((unsigned long)histCount) + ",";
  appendArray(buf, "ts", 0); buf += ",";
  appendArray(buf, "t",  1); buf += ",";
  appendArray(buf, "h",  2); buf += ",";
  appendArray(buf, "p",  3);
  buf += "}";
  server.sendContent(buf);
  server.sendContent("");   // 終了
}

void handleCsv() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.sendHeader("Content-Disposition", "attachment; filename=\"bme280_history.csv\"");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/csv", "");
  String buf;
  buf.reserve(1200);
  buf = "datetime,temperature_C,humidity_pct,pressure_hPa\r\n";
  for (uint32_t i = 0; i < histCount; i++) {
    const Sample& s = getSample(i);
    if (s.ts) {
      time_t tt = s.ts;
      struct tm tmv;
      localtime_r(&tt, &tmv);
      char tb[24];
      strftime(tb, sizeof(tb), "%Y-%m-%d %H:%M:%S", &tmv);
      buf += tb;
    } else {
      buf += "elapsed_";
      buf += String((unsigned long)(i * RECORD_INTERVAL_SEC));
      buf += "s";
    }
    buf += ',';
    buf += String(s.t100 / 100.0f, 2);
    buf += ',';
    if (s.h100 != 0xFFFF) buf += String(s.h100 / 100.0f, 2);
    buf += ',';
    buf += String(s.p10 / 10.0f, 1);
    buf += "\r\n";
    if (buf.length() > 1000) {
      server.sendContent(buf);
      buf = "";
    }
  }
  if (buf.length() > 0) server.sendContent(buf);
  server.sendContent("");   // 終了
}

// ----- センサー -----
bool initSensor() {
  const uint8_t addrs[] = {0x76, 0x77};
  for (uint8_t a : addrs) {
    if (bme.begin(a) && bme.sensorID() == 0x60) {   // BME280
      sensorType = IS_BME280;
      Serial.printf("BME280 検出 (0x%02X)\n", a);
      return true;
    }
  }
  for (uint8_t a : addrs) {
    if (bmp.begin(a)) {                              // BMP280
      sensorType = IS_BMP280;
      Serial.printf("BMP280 検出 (0x%02X)\n", a);
      return true;
    }
  }
  return false;
}

void readSensor() {
  if (sensorType == IS_BME280) {
    temperature = bme.readTemperature();
    humidity    = bme.readHumidity();
    pressure    = bme.readPressure() / 100.0F;
  } else if (sensorType == IS_BMP280) {
    temperature = bmp.readTemperature();
    humidity    = NAN;
    pressure    = bmp.readPressure() / 100.0F;
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);

  Wire.begin(PIN_SDA, PIN_SCL);
  if (!initSensor()) {
    Serial.println("センサーが見つかりません。配線とI2Cアドレスを確認してください。");
  } else {
    readSensor();
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Wi-Fi接続中");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  Serial.print("IPアドレス: http://");
  Serial.println(WiFi.localIP());

  // NTPで時刻同期(最大10秒待つ。失敗しても動作は継続)
  configTime(GMT_OFFSET_SEC, 0, "ntp.nict.jp", "pool.ntp.org");
  for (int i = 0; i < 20 && time(nullptr) < 1700000000; i++) delay(500);
  if (time(nullptr) >= 1700000000) {
    Serial.println("時刻同期OK");
  } else {
    Serial.println("時刻同期に失敗(履歴は経過時間で記録されます)");
  }

  if (MDNS.begin(HOST_NAME)) {
    Serial.printf("mDNS: http://%s.local/\n", HOST_NAME);
  }

  server.on("/", handleRoot);
  server.on("/api", handleApi);
  server.on("/history", handleHistory);
  server.on("/history.csv", handleCsv);
  server.begin();
}

void loop() {
  server.handleClient();

  if (sensorType == NONE) return;
  unsigned long now = millis();

  if (now - lastRead >= READ_INTERVAL_MS) {
    lastRead = now;
    readSensor();
  }

  if (!recordedOnce || now - lastRecord >= RECORD_INTERVAL_SEC * 1000UL) {
    if (recordSample()) {
      lastRecord = now;
      recordedOnce = true;
    }
  }
}
