#include <Adafruit_PN532.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Audio.h>
#include <vector>
#include <map>
#include <algorithm>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <stdarg.h>
#include <WiFiManager.h>   // "WiFiManager" by tzapu
#include <Preferences.h>

#define PN_CLK  8
#define PN_MISO 9
#define PN_MOSI 10
#define PN1_SS  11
#define PN2_SS  12


const int BUTTON_PIN = 3;
// Button: short press = make a story, hold 2 s = clear the round,
//         hold 5 s = show the device token, hold 10 s = open the Wi-Fi setup page
const uint32_t LONG_PRESS_MS  = 2000;
const uint32_t TOKEN_PRESS_MS = 5000;
const uint32_t SETUP_PRESS_MS = 10000;


#define I2S_BCLK 15
#define I2S_LRC  16
#define I2S_DOUT 7
const int VOLUME = 12;             // 0 to 21


#define TFT_SCK  14
#define TFT_MOSI 21
#define TFT_DC   17
#define TFT_CS   18
#define TFT_RST  38


// The one server every box talks to. Change this when the real server is online.
// Use your Render address with https, e.g. "https://story-box.onrender.com" (no trailing slash).
// For testing on your own computer you can still use "http://192.168.1.50:8000".
const char* SERVER_BASE = "https://YOUR-APP.onrender.com";

// Wi-Fi name and password are saved by WiFiManager. The device token is made by the box itself
// on its first Wi-Fi connection, kept in flash, and is also the login for the website.
Preferences prefs;
String deviceToken;     // e.g. ABCDEFGHJKLMNPQR (shown as ABCD-EFGH-JKLM-NPQR)
String apName;          // the box's own setup network
String apPass;          // random, made on first boot, shown only on the box's screen
bool tokenShown = false;


Adafruit_PN532 nfc1(PN_CLK, PN_MISO, PN_MOSI, PN1_SS);
Adafruit_PN532 nfc2(PN_CLK, PN_MISO, PN_MOSI, PN2_SS);
Adafruit_ST7735 tft(&SPI, TFT_CS, TFT_DC, TFT_RST);
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
Audio audio;

std::vector<String> uids;
struct CardInfo { String name; String cat; };
std::map<String, CardInfo> cardInfo;
uint32_t lastFetch = 0;
bool playing = false;
uint32_t playStart = 0;


// Display layout for the 128x160 TFT using a 12px Chinese font.
const int LINE_HEIGHT = 14;
const int SCREEN_LINES = 11;
const int ZONE_LINES = 2;
const int HEADER_LINES = ZONE_LINES * 2 + 1;
const int LOG_LINES = SCREEN_LINES - HEADER_LINES;
String oledLines[LOG_LINES];
int lineCount = 0;
bool oledReady = false;
std::vector<String> zoneUids[3];
String labelFor(const String& uid);

// ---------- Story pages, turned in step with the audio ----------
std::vector<String> storyLines;
String currentStoryTitle;
int currentStoryPage = 0;
const uint32_t STORY_PAGE_MS = 7000;     // fallback: ms per page when the server sends no timings
const int STORY_LINES_PER_PAGE = 9;
std::vector<uint32_t> pageStartMs;       // audio time (ms) at which each page should appear
uint32_t lastAudioSec = 0xFFFFFFFF;      // for smoothing the library's whole-second clock
uint32_t lastAudioTick = 0;

// Split UTF-8 text by complete characters and wrap it to the display width.
std::vector<String> wrapUtf8Text(const String& text, int maxWidth) {
  std::vector<String> lines;
  String line;

  for (size_t i = 0; i < text.length();) {
    uint8_t c = (uint8_t)text[i];
    size_t charLen = 1;
    if ((c & 0xE0) == 0xC0) charLen = 2;
    else if ((c & 0xF0) == 0xE0) charLen = 3;
    else if ((c & 0xF8) == 0xF0) charLen = 4;

    if (i + charLen > text.length()) charLen = 1;
    String ch = text.substring(i, i + charLen);
    i += charLen;

    if (ch == "\r") continue;
    if (ch == "\n") {
      lines.push_back(line);
      line = "";
      continue;
    }

    String candidate = line + ch;
    if (line.length() > 0 && u8g2Fonts.getUTF8Width(candidate.c_str()) > maxWidth) {
      lines.push_back(line);
      line = ch;
    } else {
      line = candidate;
    }
  }

  if (line.length() > 0 || lines.empty()) lines.push_back(line);
  return lines;
}

void drawBlock(int firstLine, int nLines, const String& text, uint16_t color) {
  int y = firstLine * LINE_HEIGHT;
  tft.fillRect(0, y, 128, nLines * LINE_HEIGHT, ST77XX_BLACK);

  std::vector<String> wrapped = wrapUtf8Text(text, 128);
  u8g2Fonts.setForegroundColor(color);
  u8g2Fonts.setFontMode(1);

  for (int i = 0; i < nLines && i < (int)wrapped.size(); i++) {
    int baseline = y + i * LINE_HEIGHT + u8g2Fonts.getFontAscent() + 1;
    u8g2Fonts.drawUTF8(0, baseline, wrapped[i].c_str());
  }
}

void addOLEDLine(const String& line) {
  if (lineCount < LOG_LINES) {
    oledLines[lineCount++] = line;
  } else {
    for (int i = 0; i < LOG_LINES - 1; i++) oledLines[i] = oledLines[i + 1];
    oledLines[LOG_LINES - 1] = line;
  }
}

String zoneText(int zone) {
  String s = "区域 " + String(zone) + ": ";
  for (size_t i = 0; i < zoneUids[zone].size(); i++) {
    s += (i == 0 ? "" : "、") + labelFor(zoneUids[zone][i]);
  }
  return s;
}

void showZones() {
  if (!oledReady) return;
  drawBlock(0, ZONE_LINES, zoneText(1), ST77XX_CYAN);
  drawBlock(ZONE_LINES, ZONE_LINES, zoneText(2), ST77XX_CYAN);
  drawBlock(ZONE_LINES * 2, 1, "--------------------", ST77XX_WHITE);
}

void updateOLED() {
  if (!oledReady) return;
  for (int i = 0; i < LOG_LINES; i++) {
    drawBlock(HEADER_LINES + i, 1, i < lineCount ? oledLines[i] : String(""), ST77XX_WHITE);
  }
}

void clearRound() {
  uids.clear();
  zoneUids[1].clear();
  zoneUids[2].clear();
  showZones();
}

void logMessage(String message) {
  Serial.println(message);
  std::vector<String> wrapped = wrapUtf8Text(message, 128);
  for (const String& part : wrapped) addOLEDLine(part);
  updateOLED();
}

void showStoryPage() {
  if (!oledReady) return;
  tft.fillScreen(ST77XX_BLACK);

  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setForegroundColor(ST77XX_CYAN);
  u8g2Fonts.drawUTF8(0, 13, currentStoryTitle.c_str());
  tft.drawFastHLine(0, 19, 128, ST77XX_WHITE);

  u8g2Fonts.setForegroundColor(ST77XX_WHITE);
  int start = currentStoryPage * STORY_LINES_PER_PAGE;
  int end = min(start + STORY_LINES_PER_PAGE, (int)storyLines.size());
  for (int i = start; i < end; i++) {
    int baseline = 34 + (i - start) * LINE_HEIGHT;
    u8g2Fonts.drawUTF8(0, baseline, storyLines[i].c_str());
  }

  if (storyLines.empty()) {
    u8g2Fonts.drawUTF8(0, 45, "服务器没有返回故事文本");
  }
}

void prepareStoryPages(const String& title, const String& story) {
  currentStoryTitle = title;
  std::vector<String> titleLines = wrapUtf8Text(currentStoryTitle, 128);
  if (!titleLines.empty()) currentStoryTitle = titleLines[0];
  storyLines = wrapUtf8Text(story, 128);
  currentStoryPage = 0;
}

// Number of characters (not bytes) in a UTF-8 string
int utf8Count(const String& s) {
  int n = 0;
  for (size_t i = 0; i < s.length(); i++) {
    if (((uint8_t)s[i] & 0xC0) != 0x80) n++;
  }
  return n;
}

// Work out when each page should appear.
// The server sends, per spoken sentence: start time, duration, and number of characters.
// We know how many characters come before each page, so we find that spot inside the right
// sentence and interpolate between the sentence's start and end.
void computePageTimes(const std::vector<uint32_t>& sStart,
                      const std::vector<uint32_t>& sDur,
                      const std::vector<uint32_t>& sChars) {
  pageStartMs.clear();
  int pages = ((int)storyLines.size() + STORY_LINES_PER_PAGE - 1) / STORY_LINES_PER_PAGE;
  if (pages <= 0) return;

  int totalChars = 0;
  std::vector<int> pageOffset;                  // characters before the first line of each page
  for (size_t i = 0; i < storyLines.size(); i++) {
    if (i % STORY_LINES_PER_PAGE == 0) pageOffset.push_back(totalChars);
    totalChars += utf8Count(storyLines[i]);
  }

  uint32_t sumSent = 0;
  for (uint32_t c : sChars) sumSent += c;
  bool haveSync = !sStart.empty() && sStart.size() == sDur.size() &&
                  sStart.size() == sChars.size() && sumSent > 0 && totalChars > 0;

  for (int p = 0; p < pages; p++) {
    if (!haveSync) {                            // no timings: just turn pages on a timer
      pageStartMs.push_back(p * STORY_PAGE_MS);
      continue;
    }
    if (p == 0) { pageStartMs.push_back(0); continue; }

    // Scale in case the spoken text differs slightly in length from the displayed text
    float target = (float)pageOffset[p] / totalChars * sumSent;
    uint32_t cum = 0;
    size_t k = 0;
    while (k + 1 < sChars.size() && cum + sChars[k] <= target) {
      cum += sChars[k];
      k++;
    }
    float within = sChars[k] ? (target - cum) / sChars[k] : 0;
    if (within > 1) within = 1;
    pageStartMs.push_back(sStart[k] + (uint32_t)(within * sDur[k]));
  }
}

// How far into the audio are we, in milliseconds?
// The library counts whole seconds, so we add the time since its last tick for a smoother value.
uint32_t playbackMs() {
  uint32_t sec = audio.getAudioCurrentTime();
  if (sec != lastAudioSec) {
    lastAudioSec = sec;
    lastAudioTick = millis();
  }
  if (sec == 0 && millis() - playStart > 6000) {      // the library clock never started: estimate
    return millis() - playStart - 1500;               // ~1.5 s guess for stream start-up
  }
  uint32_t extra = millis() - lastAudioTick;
  if (extra > 999) extra = 999;
  return sec * 1000 + extra;
}

void updateStoryPage() {
  if (pageStartMs.empty()) return;

  uint32_t now = playbackMs();
  int target = 0;
  for (size_t i = 0; i < pageStartMs.size(); i++) {
    if (now >= pageStartMs[i]) target = (int)i;
    else break;
  }

  static uint32_t lastDebug = 0;
  if (millis() - lastDebug > 5000) {                  // so you can check the timing in the Serial Monitor
    lastDebug = millis();
    Serial.printf("audio %u ms, page %d of %d\n", now, target + 1, (int)pageStartMs.size());
  }

  if (target != currentStoryPage) {
    currentStoryPage = target;
    showStoryPage();
  }
}

String getStoryText(JsonDocument& doc) {
  const char* keys[] = {"story", "story_text", "text", "content", "generated_story", "body"};
  for (const char* key : keys) {
    if (doc[key].is<const char*>()) return doc[key].as<String>();
  }
  JsonObject data = doc["data"].as<JsonObject>();
  if (!data.isNull()) {
    for (const char* key : keys) {
      if (data[key].is<const char*>()) return data[key].as<String>();
    }
  }
  return "";
}

void logPrintf(const char* fmt, ...) {
  char buf[128];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);   // never writes past the buffer
  va_end(args);
  String s(buf);
  s.trim();
  logMessage(s);
}

// Audio library messages go to Serial only: refreshing the screen for each one can make the sound stutter
void my_audio_info(Audio::msg_t m) {
  Serial.printf("%s: %s\n", m.s, m.msg);
}

bool registerDevice();

// Starts an HTTP or HTTPS request depending on SERVER_BASE.
// HTTPS here does not check the server's certificate (setInsecure): the traffic is encrypted,
// and the device token is the only secret. Pin Render's root certificate if you want to be stricter.
WiFiClient plainClient;
WiFiClientSecure tlsClient;
bool beginHttp(HTTPClient& http, const String& url) {
  if (url.startsWith("https://")) {
    tlsClient.setInsecure();
    return http.begin(tlsClient, url);
  }
  return http.begin(plainClient, url);
}

// A free Render server sleeps after 15 minutes and needs up to a minute to wake.
// Wake it with a quick request first, so the story request's own timeout is only spent on the story.
void wakeServer() {
  HTTPClient http;
  beginHttp(http, String(SERVER_BASE) + "/healthz");
  http.setTimeout(60000);
  uint32_t t0 = millis();
  int code = http.GET();
  http.end();
  Serial.printf("Server wake-up: %d after %lu ms\n", code, (unsigned long)(millis() - t0));
}

String requestStory(const std::vector<String>& cards) {
  wakeServer();
  JsonDocument doc;
  JsonArray arr = doc["uids"].to<JsonArray>();
  for (const String& u : cards) arr.add(u);
  String body;
  serializeJson(doc, body);

  for (int attempt = 0; attempt < 2; attempt++) {
    HTTPClient http;
    beginHttp(http, String(SERVER_BASE) + "/story");
    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-Device-Token", deviceToken);
    http.setTimeout(65000);   // DeepSeek + TTS; 65535 ms is the most HTTPClient accepts (it is a 16-bit value)
    int code = http.POST(body);
    if (code == 200) {
      String resp = http.getString();
      http.end();
      return resp;
    }
    if (code > 0) Serial.println(http.getString());   // the server's explanation
    http.end();
    if (code == 401 && attempt == 0 && registerDevice()) continue;   // server did not know this box yet
    logPrintf("HTTP error: %d", code);
    break;
  }
  return "";
}

void loadSettings() {
  prefs.begin("storybox", false);
  deviceToken = prefs.getString("devtoken", "");
  tokenShown  = prefs.getBool("tokshown", false);
  apPass      = prefs.getString("appass", "");
  if (apPass.length() < 8) {                       // first boot: make a random setup password
    char b[12];
    snprintf(b, sizeof(b), "%08lu", (unsigned long)(esp_random() % 100000000UL));
    apPass = b;
    prefs.putString("appass", apPass);
  }
  prefs.remove("server");                          // left over from the older firmware
  prefs.remove("token");
  prefs.end();

  char n[24];
  snprintf(n, sizeof(n), "StoryBox-%04X", (unsigned)((ESP.getEfuseMac() >> 32) & 0xFFFF));
  apName = n;
}

// Make this box's token once. Called after Wi-Fi is up, when the chip's random generator is truly random.
void ensureDeviceToken() {
  if (deviceToken.length() == 16) return;
  const char* alphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";   // no 0/O or 1/I
  String tk;
  for (int i = 0; i < 16; i++) tk += alphabet[esp_random() % 32];
  deviceToken = tk;
  prefs.begin("storybox", false);
  prefs.putString("devtoken", deviceToken);
  prefs.putBool("tokshown", false);
  prefs.end();
  tokenShown = false;
}

String prettyToken() {
  return deviceToken.substring(0, 4) + "-" + deviceToken.substring(4, 8) + "-" +
         deviceToken.substring(8, 12) + "-" + deviceToken.substring(12, 16);
}

// Tell the server this box exists. The first call creates its account; later calls do nothing.
bool registerDevice() {
  HTTPClient http;
  beginHttp(http, String(SERVER_BASE) + "/box/register");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Token", deviceToken);
  http.setTimeout(60000);   // a sleeping free Render server needs about a minute to wake up
  int code = http.POST("{}");
  if (code == 200) Serial.println("Registered: " + http.getString());
  else Serial.printf("Register failed: %d\n", code);
  http.end();
  return code == 200;
}

void waitForButtonPress() {
  while (digitalRead(BUTTON_PIN) == LOW) delay(10);          // let go first if it is still held
  while (true) {
    if (digitalRead(BUTTON_PIN) == LOW) {
      delay(30);
      if (digitalRead(BUTTON_PIN) == LOW) break;
    }
    delay(10);
  }
  while (digitalRead(BUTTON_PIN) == LOW) delay(10);
}

// Full-screen token page. Stays until the button is pressed.
void showTokenScreen() {
  Serial.println("Device token: " + prettyToken());
  if (!oledReady) return;
  String site = String(SERVER_BASE);
  site.replace("http://", "");
  site.replace("https://", "");

  tft.fillScreen(ST77XX_BLACK);
  drawBlock(0, 1, "设备令牌（网站登录用）", ST77XX_CYAN);
  u8g2Fonts.setFont(u8g2_font_ncenB14_tr);                   // bigger letters for the token
  u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
  u8g2Fonts.drawUTF8(8, 40, (deviceToken.substring(0, 4) + "-" + deviceToken.substring(4, 8)).c_str());
  u8g2Fonts.drawUTF8(8, 62, (deviceToken.substring(8, 12) + "-" + deviceToken.substring(12, 16)).c_str());
  u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312b);
  drawBlock(5, 1, "网站：", ST77XX_WHITE);
  drawBlock(6, 1, site, ST77XX_WHITE);
  drawBlock(8, 2, "请记下令牌，不要告诉别人。", ST77XX_WHITE);
  drawBlock(10, 1, "按一下按钮继续", ST77XX_CYAN);

  waitForButtonPress();

  if (!tokenShown) {
    tokenShown = true;
    prefs.begin("storybox", false);
    prefs.putBool("tokshown", true);
    prefs.end();
  }
  tft.fillScreen(ST77XX_BLACK);                              // back to the normal screen
  showZones();
  updateOLED();
}

// Shown on the box's screen while its own setup network is open
void showSetupScreen() {
  Serial.printf("Setup network: %s  password: %s\n", apName.c_str(), apPass.c_str());
  if (!oledReady) return;
  tft.fillScreen(ST77XX_BLACK);
  drawBlock(0, 2, "请用手机连接 Wi-Fi：", ST77XX_CYAN);
  drawBlock(2, 1, apName, ST77XX_WHITE);
  drawBlock(3, 1, "密码：" + apPass, ST77XX_YELLOW);
  drawBlock(5, 3, "连接后会自动打开设置页面；没有的话请访问 192.168.4.1", ST77XX_WHITE);
  drawBlock(8, 3, "在页面里选择家里的 Wi-Fi 并填写密码", ST77XX_WHITE);
}

// Connect with the saved Wi-Fi. If there is none (or it fails), open the box's own setup network.
// force = true opens the setup page even if the saved Wi-Fi works (button held for 10 s).
void runWiFiSetup(bool force) {
  WiFi.mode(WIFI_STA);
  WiFiManager wm;
  wm.setDebugOutput(false);
  wm.setConnectTimeout(20);            // seconds to try the saved Wi-Fi
  wm.setConfigPortalTimeout(300);      // seconds the setup page stays open
  wm.setAPCallback([](WiFiManager*) { showSetupScreen(); });

  WiFiManagerParameter note("<p>Choose your home Wi-Fi and enter its password. "
                            "After saving, the box shows its device token for logging in to the website.</p>"
                            "<p>选择家里的 Wi-Fi 并输入密码。保存后，盒子屏幕会显示登录网站用的设备令牌。</p>");
  wm.addParameter(&note);

  logMessage("正在连接 Wi-Fi");
  bool ok = force ? wm.startConfigPortal(apName.c_str(), apPass.c_str())
                  : wm.autoConnect(apName.c_str(), apPass.c_str());

  if (!ok) {
    logMessage("Wi-Fi 未连接，正在重启");
    delay(2000);
    ESP.restart();
  }

  if (oledReady) {                     // put the normal screen back
    tft.fillScreen(ST77XX_BLACK);
    showZones();
    updateOLED();
  }
  Serial.println("IP: " + WiFi.localIP().toString());
  ensureDeviceToken();
}

String readUid(Adafruit_PN532& nfc) {
  String s = "";
  uint8_t uid[7];
  uint8_t len;
  if (nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A, uid, &len, 100)) {
    for (uint8_t i = 0; i < len; i++) {
      if (uid[i] < 0x10) s += "0";
      s += String(uid[i], HEX);
    }
    s.toUpperCase();
  }
  return s;
}

// Download the card list (uid -> name, category) so the box can show names and check categories
bool fetchCards() {
  lastFetch = millis();
  HTTPClient http;
  beginHttp(http, String(SERVER_BASE) + "/box/cards");
  http.addHeader("X-Device-Token", deviceToken);
  http.setTimeout(60000);   // a sleeping free Render server needs about a minute to wake up
  int code = http.GET();
  if (code == 401) {                   // the server does not know this box yet
    http.end();
    if (!registerDevice()) {
      logMessage("无法连接服务器");
      return false;
    }
    beginHttp(http, String(SERVER_BASE) + "/box/cards");
    http.addHeader("X-Device-Token", deviceToken);
    http.setTimeout(60000);   // a sleeping free Render server needs about a minute to wake up
    code = http.GET();
  }
  if (code != 200) {
    logPrintf("Card list failed: %d", code);
    http.end();
    return false;
  }
  String payload = http.getString();
  http.end();

  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    logMessage("卡片列表无法读取");
    return false;
  }
  cardInfo.clear();
  for (JsonObject c : doc["cards"].as<JsonArray>()) {
    cardInfo[c["uid"].as<String>()] = {c["name"].as<String>(), c["cat"].as<String>()};
  }
  Serial.printf("%d cards loaded\n", (int)cardInfo.size());
  return true;
}

// Name to show for a UID (falls back to the UID itself)
String labelFor(const String& uid) {
  auto it = cardInfo.find(uid);
  return it != cardInfo.end() ? it->second.name : uid;
}

// Which required categories are still missing? Empty string = all present (or list not loaded)
String missingCategories() {
  if (cardInfo.empty()) return "";
  const char* required[] = {"character", "location", "event"};
  String missing;
  for (const char* r : required) {
    bool found = false;
    for (const String& u : uids) {
      auto it = cardInfo.find(u);
      if (it != cardInfo.end() && it->second.cat == r) { found = true; break; }
    }
    if (!found) {
      if (missing.length()) missing += ", ";
      missing += r;
    }
  }
  return missing;
}

void addCard(const String& s, int zone) {
  // Unknown UID: the card may have been added on the website just now, so refresh (at most every 10 s)
  if (!cardInfo.empty() && cardInfo.find(s) == cardInfo.end() && millis() - lastFetch > 10000) {
    fetchCards();
  }
  if (!cardInfo.empty() && cardInfo.find(s) == cardInfo.end()) {
    logPrintf("Unknown card: %s", s.c_str());
    return;
  }

  if (std::find(uids.begin(), uids.end(), s) != uids.end()) {
    return;   // already in this round: the zone line already lists it
  }
  uids.push_back(s);
  zoneUids[zone].push_back(s);
  Serial.printf("Zone %d: %s added (%d cards)\n", zone, labelFor(s).c_str(), (int)uids.size());
  showZones();
}

void generateAndPlay() {
  if (uids.empty()) {
    logMessage("暂无卡片");
    return;
  }

  String missing = missingCategories();
  if (missing.length()) {
    logMessage("需要: " + missing);
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    logMessage("Wi-Fi 已断开，正在重新连接……");
    WiFi.reconnect();
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) delay(200);
    if (WiFi.status() != WL_CONNECTED) {
      logMessage("仍处于离线状态。已保留卡片：再次按下以重试。");
      return;
    }
  }

  logMessage("正在生成故事……");
  String response = requestStory(uids);
  if (response.isEmpty()) {
    logMessage("失败。已保留卡片：再次按下以重试，或长按按钮以清除。");
    return;
  }

  JsonDocument resp;
  if (deserializeJson(resp, response)) {
    logMessage("Bad response from server");
    return;
  }
  String title = resp["title"] | "故事时间";
  String url = resp["audio_url"] | "";
  String storyText = getStoryText(resp);
  if (url.length() == 0) {
    logMessage("Server sent no audio_url");
    return;
  }

  Serial.printf("Title: %s\nURL: %s\n", title.c_str(), url.c_str());
  if (storyText.length() == 0) {
    Serial.println("No story text field found. Expected one of: story, story_text, text, content, generated_story, body.");
  }

  prepareStoryPages(title, storyText);

  // Sentence timings from the server -> the time each page should appear
  std::vector<uint32_t> sStart, sDur, sChars;
  for (JsonVariant v : resp["sentence_start_ms"].as<JsonArray>()) sStart.push_back(v.as<uint32_t>());
  for (JsonVariant v : resp["sentence_dur_ms"].as<JsonArray>())   sDur.push_back(v.as<uint32_t>());
  for (JsonVariant v : resp["sentence_chars"].as<JsonArray>())    sChars.push_back(v.as<uint32_t>());
  computePageTimes(sStart, sDur, sChars);
  Serial.printf("%d sentences, %d pages:", (int)sStart.size(), (int)pageStartMs.size());
  for (uint32_t t : pageStartMs) Serial.printf(" %u", t);
  Serial.println(" (ms)");

  clearRound();
  showStoryPage();
  lastAudioSec = 0xFFFFFFFF;
  lastAudioTick = millis();
  audio.connecttohost(url.c_str());
  playing = true;
  playStart = millis();
}

void setup() {
  Audio::audio_info_callback = my_audio_info;
  Serial.begin(115200);
  delay(2000);

  SPI.begin(TFT_SCK, -1, TFT_MOSI, TFT_CS);
  tft.initR(INITR_BLACKTAB);       // if the edges look wrong, try INITR_GREENTAB or INITR_REDTAB
  tft.setRotation(0);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setTextWrap(false);
  u8g2Fonts.begin(tft);
  u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312b);
  u8g2Fonts.setFontMode(1);
  oledReady = true;
  showZones();

  Serial.println("ESP32-S3 started");
  Serial.printf("PSRAM: %d bytes\n", (int)ESP.getPsramSize());
  pinMode(BUTTON_PIN, INPUT_PULLUP);



  nfc1.begin();
  nfc2.begin();
  if (!nfc1.getFirmwareVersion()) {
    logMessage("Reader 1 not found - check wiring/mode");
    while (1) delay(1000);
  }
  nfc1.SAMConfig();

  if (!nfc2.getFirmwareVersion()) {
    logMessage("Reader 2 not found - check wiring/mode");
    while (1) delay(1000);
  }
  nfc2.SAMConfig();
  Serial.println("Both readers ready");

  loadSettings();
  runWiFiSetup(false);
  if (!registerDevice()) logMessage("无法连接服务器，稍后会再试");
  if (!tokenShown) showTokenScreen();   // first successful Wi-Fi connection: show the login token
  fetchCards();                         // card names and categories from the server

  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  audio.setVolume(VOLUME);

  logMessage("准备就绪。轻点卡片，按下以生成，长按以清除。");
}

void loop() {
  vTaskDelay(1);
  audio.loop();

  // While a story plays, ignore cards and the button, and keep the pages in step with the audio
  if (playing) {
    updateStoryPage();

    if (millis() - playStart > 3000 && !audio.isRunning()) {
      playing = false;
      tft.fillScreen(ST77XX_BLACK);      // wipe the last story page
      showZones();
      updateOLED();
      logMessage("播放结束。准备好进行下一轮。");
    }
    return;
  }

  String uid1 = readUid(nfc1);
  if (uid1 != "") addCard(uid1, 1);
  String uid2 = readUid(nfc2);
  if (uid2 != "") addCard(uid2, 2);

  // Button: short press = generate, long press = clear
  if (digitalRead(BUTTON_PIN) == LOW) {
    delay(30);   // debounce
    if (digitalRead(BUTTON_PIN) == LOW) {
      uint32_t t0 = millis();
      while (digitalRead(BUTTON_PIN) == LOW) delay(10);
      uint32_t held = millis() - t0;
      if (held >= SETUP_PRESS_MS) {
        logMessage("打开 Wi-Fi 设置……");
        runWiFiSetup(true);
        ESP.restart();                 // start clean with the new settings
      } else if (held >= TOKEN_PRESS_MS) {
        showTokenScreen();
      } else if (held >= LONG_PRESS_MS) {
        clearRound();
        logMessage("回合已清除");
      } else {
        generateAndPlay();
      }
    }
  }
}
