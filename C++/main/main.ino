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
#include "provisioning_portal.h"
#include <Preferences.h>
#include <LittleFS.h>
#include <Adafruit_NeoPixel.h>

#define LED_PIN    2 
#define LED_COUNT  3      

#define PN_CLK  8
#define PN_MISO 9
#define PN_MOSI 10
#define PN1_SS  11
#define PN2_SS  12


const int BUTTON_PIN = 3;
// Card screen: press = story (asks: 我来做选择 / 直接听故事), double = token, triple = replay,
//              hold 2 s = clear, hold 5 s = favourites, hold 10 s = Wi-Fi setup.
// Choice screens (story type, 小绿's question): press = switch, double = choose, hold 2 s = back.
// Favourites page: press = next, double = play, triple = delete, hold 2 s = back.
const uint32_t LONG_PRESS_MS = 2000;
const uint32_t FAV_PRESS_MS = 5000;
const uint32_t SETUP_PRESS_MS = 10000;
const uint32_t DOUBLE_PRESS_MS = 400;   // max gap between quick presses (double / triple)
const uint32_t BUTTON_DEBOUNCE_MS = 25;

#define I2S_BCLK 15
#define I2S_LRC  16
#define I2S_DOUT 7
const int VOLUME = 12;             // 0 to 21


#define TFT_SCK  14
#define TFT_MOSI 21
#define TFT_DC   17
#define TFT_CS   18
#define TFT_RST  38


#include <time.h>
#include "server_endpoint.h"
#include "story_audio_state.h"

// The device token is created after Wi-Fi connects and is also the website login.
Preferences prefs;
String deviceToken;     // e.g. ABCDEFGHJKLMNPQR (shown as ABCD-EFGH-JKLM-NPQR)
String apName;          // the box's own setup network
String apPass;          // random, made on first boot, shown only on the box's screen
int registrationCode = 0;
int cardFetchCode = 0;
enum class OnlineState { WiFiDown, ServerDown, NotEnrolled, Ready };
OnlineState onlineState = OnlineState::WiFiDown;
uint32_t lastLinkCheck = 0;


Adafruit_NeoPixel leds(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);
Adafruit_PN532 nfc1(PN_CLK, PN_MISO, PN_MOSI, PN1_SS);
Adafruit_PN532 nfc2(PN_CLK, PN_MISO, PN_MOSI, PN2_SS);
Adafruit_ST7735 tft(&SPI, TFT_CS, TFT_DC, TFT_RST);
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
Audio audio;


// ---------- Status LEDs ----------
// LED 0 green  = everything OK (ready / making or playing a story)
// LED 1 blue   = needs Wi-Fi (blinks; steady while connecting or while the setup hotspot is open)
// LED 2 orange = needs cards (blinks until character + location + event are on the readers)
// all 3 red    = error (server not reachable, box not registered, story or audio failed)
const int LED_OK      = 0;
const int LED_NETWORK = 1;
const int LED_CARD    = 2;
const uint32_t OFF    = Adafruit_NeoPixel::Color(0, 0, 0);
const uint32_t GREEN  = Adafruit_NeoPixel::Color(0, 255, 0);
const uint32_t ORANGE = Adafruit_NeoPixel::Color(255, 90, 0);
const uint32_t BLUE   = Adafruit_NeoPixel::Color(0, 0, 255);
const uint32_t RED    = Adafruit_NeoPixel::Color(255, 0, 0);
// The LEDs sit under a white case, which soaks up a lot of light: run them bright.
// 0-255. Lower it if they glare (each lit LED draws up to ~20 mA per color at 255).
const uint8_t LED_BRIGHTNESS = 220;
const uint32_t LED_BLINK_MS = 500;
const uint32_t LED_ERROR_MS = 5000;     // how long a one-off error (e.g. story request failed) stays red

enum class LedState { Normal, NeedNetwork, NeedCard, Error };
uint32_t ledErrorUntil = 0;
void showLedsNow(LedState s);           // steady colors right now, for before blocking steps
void flashLedError();                   // red for LED_ERROR_MS
void updateLeds();                      // called from loop(): picks the state and blinks
void blinkErrorForever();               // a reader is missing: blink red until restart

// ---------- Mascot face ----------
// Happy = ready, Curious = needs cards, Sleepy = no Wi-Fi, Thinking = making the story,
// Confused = error, Wow = used for the celebrations
enum class Mood { Happy, Curious, Sleepy, Thinking, Confused, Wow };
// Where the face is: big on the status screens, small on the card screen, or not shown
enum class FaceSpot { None, Status, Ready };
FaceSpot faceSpot = FaceSpot::None;
Mood faceMood = Mood::Happy;
uint8_t faceFrame = 0;
uint32_t faceNextFrame = 0;
void setFace(FaceSpot spot, Mood mood, bool force = false);
void refreshReadyFace(bool force = false);
void animateFace();
void showTheEnd();
void showSplash();
void startWaitingScreen(bool continuing = false);
void stopWaitingScreen();
void restoreCardScreen();
void updateOnlineState(bool showAlways);

// Which page the button is working on (outside of story playback)
enum class Ui { Cards, Favorites, ConfirmDelete, AskFavorite, ModeChoice, BranchChoice };
Ui ui = Ui::Cards;
// Where the playing story came from: after a favourite, go back to the favourites page
enum class StorySource { New, Replay, Favorite, BranchPart1, BranchPart2 };
// A branching story between part 1 and part 2
struct BranchState {
  String id, title, question, options[2];
  uint32_t choiceAtMs = 0;      // where 小绿's question starts in the part-1 audio
  int sel = 0;                  // highlighted option
  bool audioDone = false;       // 小绿 has finished asking: the child may choose
  bool choiceShown = false;     // the question screen is on (during the question audio)
};
BranchState branch;
// The last story played (for the triple-press replay and favourites); defined here so the
// Arduino IDE's automatic function declarations can use it
struct LastStory {
  String title, text, url;
  std::vector<uint32_t> sStart, sDur, sChars;
};
LastStory lastStory;
int modeSel = 0;              // story type screen: 0 = 我来做选择, 1 = 直接听故事 (remembers the last one)
void drawModeChoice();
void drawBranchChoice();
void openBranchChoice();
void openModeChoice();
void startBranchStory();
void finishBranchStory(int choice);
bool roundReady();
String postStoryApi(const String& path, const String& body);
StorySource storySource = StorySource::New;
void openFavorites(bool fromStart);
void openAskFavorite();
bool canFavoriteLast();
void goHome(const char* msg);
void writeLeds(const uint32_t c[3]);
void generateAndPlay();
void replayLastStory();
bool waitForClock(uint32_t waitMs);

std::vector<String> uids;
struct CardInfo { String name; String cat; };
std::map<String, CardInfo> cardInfo;
uint32_t lastFetch = 0;
StoryAudioState storyAudio;
bool audioOutputReady = false;
bool audioEof = false;
String storyAudioUrl;
const char* audioFailure = "";


// ST7735 black-tab display, portrait (128 x 160 at rotation 0).
const int SCREEN_MAX_LINE_WIDTH = 100;
const int SCREEN_MARGIN_X = 14;
const int SCREEN_MARGIN_BOTTOM = 3;
const int LINE_HEIGHT = 14;
// WenQuanYi's complete glyph bounds extend 11 px above its baseline.
const int BODY_BASELINE_OFFSET = 11;
const int SCREEN_LINES = 11;
const int ZONE_LINES = 2;
const int HEADER_LINES = ZONE_LINES * 2 + 1;
const int FACE_LINES = 3;                // mascot face between the zones and the messages
const int LOG_LINES = SCREEN_LINES - HEADER_LINES - FACE_LINES;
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
uint32_t lastStoryPlaybackMs = 0;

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

int screenTextWidth() {
  return min((int)tft.width() - 2 * SCREEN_MARGIN_X, SCREEN_MAX_LINE_WIDTH);
}

String fitDisplayLine(String text, int width, bool alreadyClipped = false) {
  if (!alreadyClipped && u8g2Fonts.getUTF8Width(text.c_str()) <= width) return text;
  const String dots = "...";
  while (text.length() && u8g2Fonts.getUTF8Width((text + dots).c_str()) > width) {
    size_t end = text.length() - 1;
    while (end > 0 && ((uint8_t)text[end] & 0xC0) == 0x80) --end;
    text.remove(end);
  }
  return text + dots;
}

void drawCenteredText(const String& text, int baseline) {
  const String line = fitDisplayLine(text, screenTextWidth());
  int x = ((int)tft.width() - u8g2Fonts.getUTF8Width(line.c_str())) / 2;
  u8g2Fonts.drawUTF8(x, baseline, line.c_str());
}

void drawBlock(int firstLine, int nLines, const String& text, uint16_t color) {
  int y = firstLine * LINE_HEIGHT;
  const int remaining = (int)tft.height() - SCREEN_MARGIN_BOTTOM - y;
  nLines = min(nLines, remaining / LINE_HEIGHT);
  if (nLines <= 0) return;
  tft.fillRect(0, y, tft.width(), nLines * LINE_HEIGHT, ST77XX_BLACK);

  std::vector<String> wrapped = wrapUtf8Text(text, screenTextWidth());
  u8g2Fonts.setForegroundColor(color);
  u8g2Fonts.setFontMode(1);

  for (int i = 0; i < nLines && i < (int)wrapped.size(); i++) {
    int baseline = y + i * LINE_HEIGHT + BODY_BASELINE_OFFSET;
    const String line = fitDisplayLine(wrapped[i], screenTextWidth(),
                                       i == nLines - 1 && (int)wrapped.size() > nLines);
    u8g2Fonts.drawUTF8(SCREEN_MARGIN_X, baseline, line.c_str());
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
  if (!oledReady || faceSpot == FaceSpot::Status) return;   // don't write over a status screen
  for (int i = 0; i < LOG_LINES; i++) {
    drawBlock(HEADER_LINES + FACE_LINES + i, 1, i < lineCount ? oledLines[i] : String(""), ST77XX_WHITE);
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
  std::vector<String> wrapped = wrapUtf8Text(message, screenTextWidth());
  for (const String& part : wrapped) addOLEDLine(part);
  updateOLED();
}

void showStoryPage() {
  if (!oledReady) return;
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);

  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setForegroundColor(ST77XX_CYAN);
  const String heading = fitDisplayLine(storyAudio.phase == StoryAudioPhase::Failed
                             ? String(audioFailure) : currentStoryTitle, screenTextWidth());
  u8g2Fonts.drawUTF8(SCREEN_MARGIN_X, 13, heading.c_str());
  tft.drawFastHLine(SCREEN_MARGIN_X, 18, screenTextWidth(), ST77XX_WHITE);

  u8g2Fonts.setForegroundColor(ST77XX_WHITE);
  int start = currentStoryPage * STORY_LINES_PER_PAGE;
  int end = min(start + STORY_LINES_PER_PAGE, (int)storyLines.size());
  for (int i = start; i < end; i++) {
    int baseline = 30 + (i - start) * LINE_HEIGHT;
    u8g2Fonts.drawUTF8(SCREEN_MARGIN_X, baseline, storyLines[i].c_str());
  }

  if (storyLines.empty()) {
    drawBlock(2, 2, "服务器没有返回\n故事文本", ST77XX_WHITE);
  }
  if (storyAudio.phase == StoryAudioPhase::Buffering) {
    u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
    drawCenteredText("正在等待音频", tft.height() - 5);
  } else if (storyAudio.phase == StoryAudioPhase::Failed) {
    u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
    const int baseline = tft.height() - 5;
    const char* back = "长按返回";
    u8g2Fonts.drawUTF8(SCREEN_MARGIN_X, baseline, "短按重试");
    u8g2Fonts.drawUTF8(SCREEN_MARGIN_X + screenTextWidth() - u8g2Fonts.getUTF8Width(back),
                       baseline, back);
  }
}

void prepareStoryPages(const String& title, const String& story) {
  currentStoryTitle = title;
  std::vector<String> titleLines = wrapUtf8Text(currentStoryTitle, screenTextWidth());
  if (!titleLines.empty()) {
    currentStoryTitle = fitDisplayLine(titleLines[0], screenTextWidth(), titleLines.size() > 1);
  }
  storyLines = wrapUtf8Text(story, screenTextWidth());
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

// Follow the decoder's clock, never the elapsed time from when text first appeared.
uint32_t playbackMs() {
  const uint32_t ms = audio.getAudioCurrentTime() * 1000U;
  if (ms > lastStoryPlaybackMs) lastStoryPlaybackMs = ms;
  return lastStoryPlaybackMs;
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
  if (m.e == Audio::evt_eof) audioEof = true;
  if (m.e == Audio::evt_vu || m.e == Audio::evt_spectrum) return;
  Serial.printf("%s: %s\n", m.s, m.msg);
}

void failStoryAudio(const char* reason) {
  storyAudio.phase = StoryAudioPhase::Failed;
  if (audio.isRunning()) audio.stopSong();
  audioFailure = reason;
  Serial.printf("[story audio] %s\n", reason);
  showStoryPage();
}

void startStoryAudio() {
  // Stop any old session before recording the sample counter for this request.
  if (audio.isRunning()) audio.stopSong();
  audioEof = false;
  lastStoryPlaybackMs = 0;
  currentStoryPage = 0;
  branch.choiceShown = false;
  storyAudio.begin(millis(), storyPcmChunks());
  showStoryPage();
  if (!audioOutputReady) {
    failStoryAudio("音频初始化失败");
  } else if (!audio.connecttohost(storyAudioUrl.c_str())) {
    failStoryAudio("无法连接音频");
  }
}

void returnToCards(bool completed) {
  storyAudio.phase = StoryAudioPhase::Idle;
  storyAudioUrl = "";
  const StorySource from = storySource;
  storySource = StorySource::New;
  if (from == StorySource::BranchPart1) {      // part 1 is over: the child decides now
    if (completed) openBranchChoice();
    else goHome("已返回刷卡界面。");
    return;
  }
  if (completed) showTheEnd();                 // "故事讲完啦" for a few seconds
  if (from == StorySource::Favorite) {         // played from the favourites page: go back there
    openFavorites(false);
    return;
  }
  if (completed && canFavoriteLast()) {        // "喜欢这个故事吗？ 双击收藏"
    openAskFavorite();
    return;
  }
  goHome(completed ? "播放结束。准备好进行下一轮。" : "已返回刷卡界面。");
}

void serviceStoryAudio() {
  const StoryAudioEvent event = storyAudio.poll(millis(), storyPcmChunks(),
                                                audio.isRunning(), audioEof);
  switch (event) {
    case StoryAudioEvent::Started:
      Serial.println("[story audio] decoded samples reached output buffer");
      showStoryPage();
      break;
    case StoryAudioEvent::Complete: returnToCards(true); return;
    case StoryAudioEvent::StartTimeout: failStoryAudio("等待音频超时"); return;
    case StoryAudioEvent::Stalled: failStoryAudio("音频缓冲超时"); return;
    case StoryAudioEvent::Stopped:
      failStoryAudio(storyAudio.phase == StoryAudioPhase::Buffering
                       ? "音频未能启动" : "音频播放中断");
      return;
    case StoryAudioEvent::None: break;
  }
  if (storyAudio.phase == StoryAudioPhase::Playing) {
    // Branching story, part 1: when 小绿 starts asking (choice_at_ms), show the question and options.
    // (+500: the audio clock counts whole seconds, so this lands on time on average)
    if (storySource == StorySource::BranchPart1 && branch.choiceAtMs > 0 &&
        playbackMs() + 500 >= branch.choiceAtMs) {
      if (!branch.choiceShown) {
        branch.choiceShown = true;
        drawBranchChoice();
      }
    } else {
      updateStoryPage();
    }
  }
}

bool registerDevice();

// HTTPS certificate checks need the real date. Start NTP once, then wait (up to waitMs)
// until the clock is set. Without the wait, the first server checks after power-on fail
// and the box shows "云服务未连接" until the next retry.
bool waitForClock(uint32_t waitMs) {
  static bool clockStarted = false;
  if (!clockStarted) {
    configTime(0, 0, "ntp.aliyun.com", "pool.ntp.org");
    clockStarted = true;
  }
  const uint32_t start = millis();
  while (time(nullptr) < 1700000000) {
    if (millis() - start >= waitMs) {
      Serial.println("Clock not set yet (NTP)");
      return false;
    }
    delay(100);
  }
  return true;
}

// Production HTTPS requires the issuing CA; never skip certificate validation.
WiFiClient plainClient;
WiFiClientSecure tlsClient;
bool beginHttp(HTTPClient& http, const String& url) {
  if (url.startsWith("https://")) {
    if (!SERVER_ROOT_CA[0]) return false;
    if (!waitForClock(5000)) return false;   // certificate checks need the real time
    tlsClient.setCACert(SERVER_ROOT_CA);
    return http.begin(tlsClient, url);
  }
  return url.startsWith("http://") && http.begin(plainClient, url);
}

String requestStory(const std::vector<String>& cards) {
  JsonDocument doc;
  JsonArray arr = doc["uids"].to<JsonArray>();
  for (const String& u : cards) arr.add(u);
  String body;
  serializeJson(doc, body);
  return postStoryApi("/story", body);
}

// POST to a story endpoint (/story, /story/branch/start, /story/branch/finish). Returns "" on failure.
String postStoryApi(const String& path, const String& body) {
  for (int attempt = 0; attempt < 2; attempt++) {
    HTTPClient http;
    beginHttp(http, String(SERVER_BASE) + path);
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
    Serial.printf("HTTP error: %d\n", code);   // Serial only: the waiting animation owns the screen now
    break;
  }
  return "";
}

void loadSettings() {
  prefs.begin("storybox", false);
  deviceToken = prefs.getString("devtoken", "");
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
  prefs.end();
}


// Tell the server this box exists. The first call creates its account; later calls do nothing.
bool registerDevice() {
  registrationCode = 0;
  HTTPClient http;
  if (!beginHttp(http, String(SERVER_BASE) + "/box/register")) return false;
  http.setConnectTimeout(3200);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Token", deviceToken);
  http.setTimeout(4500);
  const int code = http.POST("{}");
  registrationCode = code;
  if (code == 200) Serial.println("Registered: " + http.getString());
  else Serial.printf("Register failed: %d\n", code);
  http.end();
  return code == 200;
}

void waitForButtonPress() {
  while (digitalRead(BUTTON_PIN) == LOW) delay(10);
  while (digitalRead(BUTTON_PIN) == HIGH) delay(10);
  delay(BUTTON_DEBOUNCE_MS);
  while (digitalRead(BUTTON_PIN) == LOW) delay(10);
}

void showTokenScreen() {
  if (!oledReady || deviceToken.length() != 16) return;

  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  drawBlock(0, 1, "设备令牌", ST77XX_CYAN);
  const String tokenTop = deviceToken.substring(0, 4) + "-" + deviceToken.substring(4, 8);
  const String tokenBottom = deviceToken.substring(8, 12) + "-" + deviceToken.substring(12, 16);
  // Nine fixed-width positions fit each complete line in portrait.
  u8g2Fonts.setFont(u8g2_font_9x15B_tf);
  u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
  drawCenteredText(tokenTop, 39);
  drawCenteredText(tokenBottom, 60);
  u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
  drawBlock(5, 2, "用于登录管理后台", ST77XX_WHITE);
  drawBlock(7, 2, "请勿分享令牌", ST77XX_WHITE);
  drawBlock(10, 1, "按一下返回", ST77XX_CYAN);

  waitForButtonPress();
}

// Shown on the box's screen while its own setup network is open
void showSetupScreen() {
  Serial.printf("Setup network: %s\n", apName.c_str());
  if (!oledReady) return;
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  drawBlock(0, 2, "请连接盒子热点", ST77XX_CYAN);
  drawBlock(2, 1, apName, ST77XX_WHITE);
  drawBlock(3, 2, "密码：" + apPass, ST77XX_YELLOW);
  drawBlock(5, 3, "连上热点后，\n打开手机配网页", ST77XX_WHITE);
  drawBlock(8, 3, "选择 2.4G 网络\n输入 Wi-Fi 密码", ST77XX_WHITE);
}

// Try saved Wi-Fi automatically. Only an explicit long press starts the hotspot.
// force = true opens the setup page even if the saved Wi-Fi works (button held for 10 s).
bool connectSavedWiFi(uint32_t waitMs) {
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  PortalCredentials saved{};
  if (readPortalCredentials(saved)) {
    WiFi.begin(saved.ssid, saved.password[0] ? saved.password : nullptr);
  } else {
    WiFi.begin();
  }
  const uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < waitMs) delay(50);
  return WiFi.status() == WL_CONNECTED;
}

void runWiFiSetup(bool force) {
  logMessage("正在连接 Wi-Fi");
  showLedsNow(LedState::NeedNetwork);          // steady blue while connecting / hotspot is open
  if (!force) connectSavedWiFi(10000);
  if (force) {
    ProvisioningPortal portal;
    showSetupScreen();
    if (!portal.open(apName, apPass)) connectSavedWiFi(7000);
  }
  if (WiFi.status() == WL_CONNECTED) {
    ensureDeviceToken();
    if (strncmp(SERVER_BASE, "https://", 8) == 0) {
      logMessage("正在同步时间");
      waitForClock(8000);                      // set the clock now, before the first server check
    }
  }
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
  cardFetchCode = 0;
  HTTPClient http;
  if (!beginHttp(http, String(SERVER_BASE) + "/box/cards")) return false;
  http.setConnectTimeout(3200);
  http.addHeader("X-Device-Token", deviceToken);
  http.setTimeout(4500);
  int code = http.GET();
  cardFetchCode = code;
  if (code == 401) {                   // the server does not know this box yet
    http.end();
    if (!registerDevice()) {
      cardFetchCode = registrationCode;
      return false;
    }
    if (!beginHttp(http, String(SERVER_BASE) + "/box/cards")) return false;
    http.setConnectTimeout(3200);
    http.addHeader("X-Device-Token", deviceToken);
    http.setTimeout(4500);
    code = http.GET();
    cardFetchCode = code;
  }
  if (code != 200) {
    logPrintf("Card list failed: %d", code);
    http.end();
    return false;
  }
  String payload = http.getString();
  http.end();

  JsonDocument doc;
  if (deserializeJson(doc, payload) || !doc["cards"].is<JsonArray>()) {
    Serial.println("Invalid cards payload");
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

// ---------- Mascot: the ALL FOR ONE crocodile (drawn with simple shapes, no image files) ----------

constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
const uint16_t CROC_GREEN = rgb565(132, 214, 90); // the logo's green
const uint16_t INK       = rgb565(26, 26, 26);     // outline, pupils, mouth
const uint16_t MOUTH_COL = rgb565(90, 22, 22);
const uint16_t CHEEK     = rgb565(255, 130, 140);
const uint16_t ZZZ_COL   = rgb565(120, 170, 255);
const uint16_t SPARKLE   = rgb565(255, 240, 120);
const uint16_t NIGHT     = rgb565(15, 25, 70);

// Face buffers: drawn off-screen, then copied to the screen in one go
const int FACE_W = 100, BIG_FACE_H = 56, SMALL_FACE_H = 40;
const int FACE_X = 14;                                        // same left margin as the text
const int BIG_FACE_Y = 0;                                     // status screens: lines 0-3
const int SMALL_FACE_Y = HEADER_LINES * LINE_HEIGHT + 1;      // card screen: between zones and messages
GFXcanvas16* bigFace = nullptr;
GFXcanvas16* smallFace = nullptr;

// A small 4-point star
void drawSparkle(Adafruit_GFX& g, int x, int y, int r, uint16_t color) {
  g.drawFastHLine(x - r, y, 2 * r + 1, color);
  g.drawFastVLine(x, y - r, 2 * r + 1, color);
  if (r >= 2) {
    g.drawPixel(x - 1, y - 1, color); g.drawPixel(x + 1, y - 1, color);
    g.drawPixel(x - 1, y + 1, color); g.drawPixel(x + 1, y + 1, color);
  }
}

// Draw one frame of the crocodile (the product logo) into a buffer.
// The croc is designed in a 100 x 56 box and scaled to the buffer's height.
// frame (0-3) moves the animation; dy moves him up/down (for hopping); bg is the background color.
void drawFace(GFXcanvas16& g, Mood mood, uint8_t frame, int dy = 0, uint16_t bg = ST77XX_BLACK) {
  g.fillScreen(bg);
  const float k = g.height() / 56.0f;                       // 1.0 big face, ~0.71 small face
  const int ox = (g.width() - (int)(100 * k)) / 2;
  auto X = [&](float v) { return ox + (int)lroundf(v * k); };
  auto Y = [&](float v) { return (int)lroundf(v * k) + dy; };
  auto R = [&](float v) { return max(1, (int)lroundf(v * k)); };
  auto line2 = [&](float x0, float y0, float x1, float y1, uint16_t c) {   // 2 px thick line
    g.drawLine(X(x0), Y(y0), X(x1), Y(y1), c);
    g.drawLine(X(x0), Y(y0) + 1, X(x1), Y(y1) + 1, c);
  };

  // Head shapes: back of the head, long snout, two eye bumps, nostril bump
  const bool curious = mood == Mood::Curious;
  const float rEyeY = curious ? 16 : 18;                    // curious: one eye bump sits higher
  struct Shape { bool round; float x, y, w, h, r; };
  const Shape shapes[5] = {
    {true, 4, 20, 56, 32, 12}, {true, 28, 28, 68, 20, 10},
    {false, 20, 19, 0, 0, 12}, {false, 42, curious ? 17.0f : 19.0f, 0, 0, curious ? 13.0f : 12.0f},
    {false, 88, 28, 0, 0, 4}};
  for (int pass = 0; pass < 2; pass++) {                    // pass 0: dark outline, pass 1: green
    const uint16_t c = pass == 0 ? INK : CROC_GREEN;
    const float grow = pass == 0 ? 2 : 0;
    for (const Shape& s : shapes) {
      if (s.round) g.fillRoundRect(X(s.x - grow), Y(s.y - grow), R(s.w + 2 * grow), R(s.h + 2 * grow),
                                   R(s.r + grow), c);
      else g.fillCircle(X(s.x), Y(s.y), R(s.r + grow), c);
    }
  }
  g.fillCircle(X(86), Y(27), 1, INK);                       // nostrils
  g.fillCircle(X(91), Y(27), 1, INK);

  // Eyes
  const float ex[2] = {20, 42}, ey[2] = {18, rEyeY};
  const bool blink = mood == Mood::Happy && (frame == 1 || frame == 3);
  const bool closed = mood == Mood::Sleepy || blink;
  for (int i = 0; i < 2; i++) {
    g.fillCircle(X(ex[i]), Y(ey[i]), R(9), INK);
    g.fillCircle(X(ex[i]), Y(ey[i]), R(8), closed ? CROC_GREEN : ST77XX_WHITE);
    if (closed) line2(ex[i] - 7, ey[i], ex[i] + 7, ey[i], INK);     // closed eyelid
  }
  if (!closed) {
    float px = 0, py = 1, pr[2] = {4, 4};
    if (mood == Mood::Curious)  px = (frame % 4 == 0) ? -3 : (frame % 4 == 2) ? 3 : 0;
    if (mood == Mood::Thinking) { px = 3; py = -3; }
    if (mood == Mood::Confused) pr[1] = 2;                  // one small, one big pupil
    if (mood == Mood::Wow)      pr[0] = pr[1] = 5;
    for (int i = 0; i < 2; i++) {
      g.fillCircle(X(ex[i] + px), Y(ey[i] + py), R(pr[i]), INK);
      if (mood == Mood::Happy || mood == Mood::Wow)         // little shine
        g.drawPixel(X(ex[i] + px - 1.5f), Y(ey[i] + py - 1.5f), ST77XX_WHITE);
    }
  }

  // Mouth along the snout
  switch (mood) {
    case Mood::Happy:                                       // back of the mouth curls up = smile
      line2(9, 33, 13, 40, INK); line2(13, 40, 22, 42, INK); line2(22, 42, 92, 42, INK);
      g.fillCircle(X(27), Y(37), R(3), CHEEK);
      break;
    case Mood::Wow: {                                       // jaws open with teeth
      g.fillTriangle(X(12), Y(38), X(94), Y(33), X(94), Y(47), MOUTH_COL);
      g.fillTriangle(X(12), Y(38), X(94), Y(47), X(12), Y(43), MOUTH_COL);
      line2(12, 38, 94, 33, INK);
      line2(12, 43, 94, 47, INK);
      for (int x = 30; x < 90; x += 12) {
        const float t = 38 - (x - 12) * 0.06f;
        g.fillTriangle(X(x), Y(t), X(x + 5), Y(t - 0.5f), X(x + 2.5f), Y(t + 3.5f), ST77XX_WHITE);
      }
      g.fillCircle(X(27), Y(35), R(3), CHEEK);
      break;
    }
    case Mood::Confused:                                    // wavy mouth
      for (int i = 0; i < 9; i++) {
        const float x0 = 12 + i * 8.9f, x1 = x0 + 8.9f;
        line2(x0, i % 2 ? 39 : 43, x1, i % 2 ? 43 : 39, INK);
      }
      break;
    case Mood::Sleepy:                                      // relaxed mouth, a little drool bubble
      line2(12, 42, 92, 42, INK);
      g.fillCircle(X(22), Y(45), R(2), INK);
      break;
    default:                                                // curious / thinking: straight mouth
      line2(12, 42, 92, 42, INK);
      break;
  }

  // Extras above the snout (these don't hop)
  const int big = k > 0.9f ? 2 : 1;                         // text size for the big / small face
  switch (mood) {
    case Mood::Sleepy:
      g.setTextColor(ZZZ_COL);
      for (int i = 0; i < frame % 4; i++) {
        g.setTextSize(i == 0 ? 1 : big);
        g.setCursor(ox + (int)((62 + i * 11) * k), (int)((10 - i * 4) * k));
        g.print(i == 0 ? "z" : "Z");
      }
      break;
    case Mood::Thinking:
      for (int i = 0; i < frame % 4; i++) g.fillCircle(ox + (int)((66 + i * 8) * k), (int)(10 * k), R(2.5f), ST77XX_WHITE);
      break;
    case Mood::Confused:
      g.setTextColor(ST77XX_RED);
      g.setTextSize(big);
      g.setCursor(ox + (int)(78 * k), (int)((frame % 2 ? 2 : 5) * k));
      g.print("?");
      break;
    case Mood::Wow: {
      const bool a = frame % 2 == 0;
      drawSparkle(g, ox + (int)(64 * k), (int)((a ? 8 : 12) * k), a ? 4 : 2, SPARKLE);
      drawSparkle(g, ox + (int)(76 * k), (int)((a ? 14 : 6) * k), a ? 2 : 4, ST77XX_WHITE);
      drawSparkle(g, ox + (int)(90 * k), (int)((a ? 6 : 14) * k), a ? 4 : 2, SPARKLE);
      drawSparkle(g, ox - 4, g.height() - (a ? 6 : 12), a ? 2 : 3, ST77XX_WHITE);
      break;
    }
    default: break;
  }
}

// How long each frame stays on screen
uint32_t faceFrameMs(Mood mood, uint8_t frame) {
  switch (mood) {
    case Mood::Happy:    return (frame == 1 || frame == 3) ? 150 : 3000;   // blink every ~3 s
    case Mood::Curious:  return 700;
    case Mood::Sleepy:   return 700;
    case Mood::Thinking: return 400;
    case Mood::Confused: return 500;
    default:             return 150;
  }
}

void drawFaceNow() {
  if (!oledReady || faceSpot == FaceSpot::None) return;
  GFXcanvas16* c = faceSpot == FaceSpot::Status ? bigFace : smallFace;
  if (!c || !c->getBuffer()) return;
  drawFace(*c, faceMood, faceFrame);
  tft.drawRGBBitmap(FACE_X, faceSpot == FaceSpot::Status ? BIG_FACE_Y : SMALL_FACE_Y,
                    c->getBuffer(), c->width(), c->height());
}

void setFace(FaceSpot spot, Mood mood, bool force) {
  if (!force && spot == faceSpot && mood == faceMood) return;   // keep the animation going
  faceSpot = spot;
  faceMood = mood;
  faceFrame = 0;
  faceNextFrame = millis() + faceFrameMs(mood, 0);
  drawFaceNow();
}

// Card screen: happy when the needed cards are in, curious while some are missing
void refreshReadyFace(bool force) {
  if (onlineState != OnlineState::Ready || storyAudio.phase != StoryAudioPhase::Idle) return;
  const Mood m = (!uids.empty() && missingCategories().isEmpty()) ? Mood::Happy : Mood::Curious;
  setFace(FaceSpot::Ready, m, force);
}

// Called from loop(): next frame when it is due. Only redraws the face area.
void animateFace() {
  if (faceSpot == FaceSpot::None) return;
  if (faceSpot == FaceSpot::Ready && faceMood == Mood::Confused &&
      (int32_t)(millis() - ledErrorUntil) >= 0) {       // the error has passed: back to normal
    refreshReadyFace(true);
    return;
  }
  if ((int32_t)(millis() - faceNextFrame) < 0) return;
  faceFrame = (faceFrame + 1) % 4;
  faceNextFrame = millis() + faceFrameMs(faceMood, faceFrame);
  drawFaceNow();
}

// A few quick frames on the card screen (short, so the readers barely pause)
void playFaceFrames(Mood mood, int frames, uint32_t frameMs, const int* hop) {
  if (!oledReady || faceSpot != FaceSpot::Ready || !smallFace || !smallFace->getBuffer()) return;
  for (int f = 0; f < frames; f++) {
    drawFace(*smallFace, mood, f, hop ? hop[f] : 0);
    tft.drawRGBBitmap(FACE_X, SMALL_FACE_Y, smallFace->getBuffer(), smallFace->width(), smallFace->height());
    delay(frameMs);
  }
}

// Celebration 1: a card was scanned -> "wow" with twinkling sparkles (about half a second)
void celebrateCard() {
  playFaceFrames(Mood::Wow, 4, 120, nullptr);
}

// Celebration 2: all needed cards are in -> the face hops, then "press the button"
void celebrateReady() {
  static const int hop[7] = {0, -3, 0, -3, 0, -3, 0};
  playFaceFrames(Mood::Wow, 7, 140, hop);
  logMessage("卡片齐啦！按一下按钮讲故事");
}

// "ALL FOR ONE" with each letter in a different color, like the logo
void drawBrandText(int baseline) {
  static const uint16_t colors[] = {ST77XX_RED, rgb565(255, 150, 0), ST77XX_YELLOW, CROC_GREEN,
                                    ST77XX_CYAN, rgb565(90, 140, 255), rgb565(230, 90, 220)};
  const char* text = "ALL FOR ONE";
  u8g2Fonts.setFont(u8g2_font_9x15B_tf);
  u8g2Fonts.setFontMode(1);
  int x = (tft.width() - u8g2Fonts.getUTF8Width(text)) / 2;
  int ci = 0;
  for (const char* p = text; *p; p++) {
    char ch[2] = {*p, 0};
    if (*p != ' ') u8g2Fonts.setForegroundColor(colors[ci++ % 7]);
    x += u8g2Fonts.drawUTF8(x, baseline, ch);
  }
  u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);           // back to the normal Chinese font
}

// Start-up: the croc smiles and blinks above "ALL FOR ONE" (~2 s)
void showSplash() {
  if (!oledReady || !bigFace || !bigFace->getBuffer()) return;
  tft.fillScreen(ST77XX_BLACK);
  drawBrandText(118);
  const uint8_t frames[] = {0, 1, 0};
  const uint32_t ms[] = {900, 150, 950};
  for (int i = 0; i < 3; i++) {
    drawFace(*bigFace, Mood::Happy, frames[i]);
    tft.drawRGBBitmap(FACE_X, 40, bigFace->getBuffer(), bigFace->width(), bigFace->height());
    delay(ms[i]);
  }
}

// Celebration 3: the story has finished -> night sky, moon, the croc falls asleep,
// "故事讲完啦！" and "ALL FOR ONE" (~3 s)
void showTheEnd() {
  if (!oledReady) return;
  faceSpot = FaceSpot::None;
  tft.fillScreen(NIGHT);
  tft.fillCircle(104, 20, 13, SPARKLE);          // moon...
  tft.fillCircle(111, 15, 12, NIGHT);            // ...cut into a crescent

  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setForegroundColor(ST77XX_WHITE);
  drawCenteredText("故事讲完啦！", 120);
  drawBrandText(146);

  const int stars[5][2] = {{12, 10}, {40, 6}, {70, 16}, {20, 30}, {120, 44}};
  for (int t = 0; t < 7; t++) {
    if (bigFace && bigFace->getBuffer()) {        // sleeping croc, "z Z Z" growing
      drawFace(*bigFace, Mood::Sleepy, t % 4, 0, NIGHT);
      tft.drawRGBBitmap(FACE_X, 44, bigFace->getBuffer(), bigFace->width(), bigFace->height());
    }
    for (int i = 0; i < 5; i++) {                 // stars twinkle: big and small take turns
      drawSparkle(tft, stars[i][0], stars[i][1], 4, NIGHT);
      const bool big = (i + t) % 2 == 0;
      drawSparkle(tft, stars[i][0], stars[i][1], big ? 4 : 2, big ? SPARKLE : ST77XX_WHITE);
    }
    delay(430);
  }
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
  const bool wasComplete = !uids.empty() && missingCategories().isEmpty();
  uids.push_back(s);
  zoneUids[zone].push_back(s);
  Serial.printf("Zone %d: %s added (%d cards)\n", zone, labelFor(s).c_str(), (int)uids.size());
  showZones();

  if (!wasComplete && missingCategories().isEmpty()) celebrateReady();   // all needed cards are in
  else celebrateCard();                                                    // one more card
  refreshReadyFace(true);
}

// ---------- Replay: three quick presses play the last story again ----------
// The last story (title, text, page timings, audio link) is kept in flash, so it survives a restart.
// The MP3 itself stays on the server; the server keeps the newest files, so a very old story
// may be gone (the box then shows its normal "audio failed" screen).

String storyToJson(const LastStory& st) {
  JsonDocument d;
  d["t"] = st.title;
  d["x"] = st.text;
  d["u"] = st.url;
  JsonArray a = d["s"].to<JsonArray>(); for (uint32_t v : st.sStart) a.add(v);
  JsonArray b = d["d"].to<JsonArray>(); for (uint32_t v : st.sDur)   b.add(v);
  JsonArray c = d["c"].to<JsonArray>(); for (uint32_t v : st.sChars) c.add(v);
  String out;
  serializeJson(d, out);
  return out;
}

bool storyFromJson(const String& raw, LastStory& st) {
  JsonDocument d;
  if (raw.isEmpty() || deserializeJson(d, raw)) return false;
  st.title = d["t"] | "";
  st.text  = d["x"] | "";
  st.url   = d["u"] | "";
  st.sStart.clear(); st.sDur.clear(); st.sChars.clear();
  for (JsonVariant v : d["s"].as<JsonArray>()) st.sStart.push_back(v.as<uint32_t>());
  for (JsonVariant v : d["d"].as<JsonArray>()) st.sDur.push_back(v.as<uint32_t>());
  for (JsonVariant v : d["c"].as<JsonArray>()) st.sChars.push_back(v.as<uint32_t>());
  return !st.url.isEmpty();
}

void saveLastStory() {
  const String out = storyToJson(lastStory);
  if (out.length() > 8000) {                     // unusually long: keep it for this session only
    Serial.println("Last story too long to save in flash");
    return;
  }
  prefs.begin("storybox", false);
  prefs.putBytes("laststory", out.c_str(), out.length());
  prefs.end();
}

void loadLastStory() {
  prefs.begin("storybox", true);
  const size_t n = prefs.getBytesLength("laststory");
  String raw;
  if (n > 0 && n <= 8000) {
    std::vector<char> buf(n + 1, 0);
    prefs.getBytes("laststory", buf.data(), n);
    raw = buf.data();
  }
  prefs.end();
  if (storyFromJson(raw, lastStory)) Serial.printf("Last story loaded: %s\n", lastStory.title.c_str());
}

void replayLastStory() {
  if (lastStory.url.isEmpty()) {
    logMessage("还没有讲过故事哦");
    return;
  }
  if (onlineState != OnlineState::Ready || WiFi.status() != WL_CONNECTED) {
    updateOnlineState(true);                     // shows what is wrong (Wi-Fi / server)
    return;
  }
  Serial.println("Replaying: " + lastStory.title);
  storySource = StorySource::Replay;
  prepareStoryPages(lastStory.title, lastStory.text);
  computePageTimes(lastStory.sStart, lastStory.sDur, lastStory.sChars);
  storyAudioUrl = lastStory.url;                 // this round's cards stay on the readers
  startStoryAudio();
}

// ---------- Favourites page (on the box) ----------
// Hold 5 s: open. Press once: next story. Double press: play. Triple press: delete (asks first).
// Hold 2 s: back. After a story ends, double press on "喜欢这个故事吗？" to add it.
// Each favourite is a small JSON file in the box's flash (LittleFS, /fav/<id>.json).
// The server pins its MP3 (POST /box/favorite) so the cleanup never deletes it.

const int MAX_FAVS = 20;
const uint32_t ASK_FAV_MS = 8000;               // how long "喜欢这个故事吗？" waits for a double press
const uint32_t FAV_IDLE_MS = 60000;             // favourites page closes itself after 1 minute
struct FavEntry { uint32_t id; String title; String url; };
std::vector<FavEntry> favs;                     // newest first
bool favFsReady = false;
int favSel = 0;                                 // selected row on the favourites page
uint32_t lastUiActivity = 0;
uint32_t askStartedAt = 0;
LastStory favPlaying;                           // the favourite being played

String audioName(const String& url) { return url.substring(url.lastIndexOf('/') + 1); }

bool isFavorite(const String& url) {
  for (const FavEntry& f : favs) if (f.url == url) return true;
  return false;
}

// Is there a just-played story that could still be added?
bool canFavoriteLast() {
  return favFsReady && !lastStory.url.isEmpty() && !isFavorite(lastStory.url);
}

int favRowCount() { return (int)favs.size() + (canFavoriteLast() ? 1 : 0); }
// Row -> index in favs, or -1 for the "+ 收藏刚才的故事" row
int favIndexOfRow(int row) { return canFavoriteLast() ? row - 1 : row; }

String favPath(uint32_t id) { return "/fav/" + String(id) + ".json"; }

void loadFavList() {
  favs.clear();
  File dir = LittleFS.open("/fav");
  if (!dir || !dir.isDirectory()) return;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String name = f.name();
    name = name.substring(name.lastIndexOf('/') + 1);   // "12.json"
    const uint32_t id = name.toInt();
    const String raw = f.readString();
    f.close();
    LastStory st;
    if (id == 0 || !storyFromJson(raw, st)) continue;
    favs.push_back({id, st.title.length() ? st.title : String("故事"), st.url});
  }
  std::sort(favs.begin(), favs.end(), [](const FavEntry& a, const FavEntry& b) { return a.id > b.id; });
  Serial.printf("%d favourites loaded\n", (int)favs.size());
}

void initFavorites() {
  favFsReady = LittleFS.begin(true);            // formats the flash area the first time
  if (!favFsReady) {
    Serial.println("LittleFS failed: favourites are off (check the partition scheme has SPIFFS)");
    return;
  }
  if (!LittleFS.exists("/fav")) LittleFS.mkdir("/fav");
  loadFavList();
}

// Ask the server to keep (or stop keeping) a story's MP3
bool pinOnServer(const String& url, bool keep) {
  HTTPClient http;
  if (!beginHttp(http, String(SERVER_BASE) + "/box/favorite")) return false;
  http.setConnectTimeout(3200);
  http.setTimeout(4500);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Token", deviceToken);
  const String body = String("{\"audio\":\"") + audioName(url) + "\",\"keep\":" + (keep ? "true" : "false") + "}";
  const int code = http.POST(body);
  if (code != 200) Serial.printf("Favourite pin failed: %d\n", code);
  http.end();
  return code == 200;
}

// Returns nullptr when saved, otherwise a short message for the screen
const char* addFavorite(const LastStory& st) {
  if (!favFsReady) return "收藏功能不可用";
  if (isFavorite(st.url)) return nullptr;
  if ((int)favs.size() >= MAX_FAVS) return "收藏已满20个";
  if (WiFi.status() != WL_CONNECTED || !pinOnServer(st.url, true)) return "收藏失败，请重试";

  prefs.begin("storybox", false);
  uint32_t id = prefs.getUInt("favnext", 1);
  if (id < 1) id = 1;
  prefs.putUInt("favnext", id + 1);
  prefs.end();

  File f = LittleFS.open(favPath(id), "w");
  const String json = storyToJson(st);
  if (!f || f.print(json) != json.length()) {
    if (f) f.close();
    LittleFS.remove(favPath(id));
    pinOnServer(st.url, false);
    return "保存失败";
  }
  f.close();
  favs.insert(favs.begin(), {id, st.title.length() ? st.title : String("故事"), st.url});
  Serial.printf("Favourite added: %s\n", st.title.c_str());
  return nullptr;
}

void removeFavorite(int idx) {
  if (idx < 0 || idx >= (int)favs.size()) return;
  if (WiFi.status() == WL_CONNECTED) pinOnServer(favs[idx].url, false);   // best effort
  LittleFS.remove(favPath(favs[idx].id));
  favs.erase(favs.begin() + idx);
}

// A heart from two circles and a triangle (r = size of each half)
void drawHeart(Adafruit_GFX& g, int cx, int cy, int r, uint16_t color) {
  g.fillCircle(cx - r, cy, r, color);
  g.fillCircle(cx + r, cy, r, color);
  g.fillTriangle(cx - 2 * r, cy + r / 3, cx + 2 * r, cy + r / 3, cx, cy + 2 * r + r / 2, color);
}

const uint16_t HEART_COL = rgb565(240, 60, 90);

void drawFavoritesPage() {
  if (!oledReady) return;
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
  u8g2Fonts.setFontMode(1);

  // Header: heart, title, count
  drawHeart(tft, 10, 7, 3, HEART_COL);
  u8g2Fonts.setForegroundColor(ST77XX_CYAN);
  u8g2Fonts.drawUTF8(22, 13, "我的收藏");
  const String count = String(favs.size()) + "/" + String(MAX_FAVS);
  u8g2Fonts.setForegroundColor(ST77XX_WHITE);
  u8g2Fonts.drawUTF8(124 - u8g2Fonts.getUTF8Width(count.c_str()), 13, count.c_str());
  tft.drawFastHLine(4, 18, 120, ST77XX_WHITE);

  const int rows = favRowCount();
  if (rows == 0) {
    u8g2Fonts.setForegroundColor(ST77XX_WHITE);
    drawCenteredText("还没有收藏的故事", 60);
    u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
    drawCenteredText("故事讲完后，", 84);
    drawCenteredText("双击就能收藏", 100);
  } else {
    favSel = constrain(favSel, 0, rows - 1);
    const int VISIBLE = 7, ROW_H = 15, TOP = 22;
    const int first = constrain(favSel - VISIBLE / 2, 0, max(0, rows - VISIBLE));
    for (int r = first; r < min(rows, first + VISIBLE); r++) {
      const int y = TOP + (r - first) * ROW_H;
      const bool sel = r == favSel;
      if (sel) tft.fillRoundRect(2, y, 124, ROW_H - 1, 3, ST77XX_YELLOW);
      const int idx = favIndexOfRow(r);
      String label;
      uint16_t color;
      if (idx < 0) {
        label = "+ 收藏刚才的故事";
        color = sel ? ST77XX_BLACK : CROC_GREEN;
      } else {
        label = String(idx + 1) + " " + favs[idx].title;
        color = sel ? ST77XX_BLACK : ST77XX_WHITE;
      }
      u8g2Fonts.setForegroundColor(color);
      u8g2Fonts.drawUTF8(6, y + 12, fitDisplayLine(label, 116).c_str());
    }
    if (first > 0) tft.fillTriangle(120, 21, 124, 21, 122, 19, ST77XX_WHITE);               // more above
    if (first + VISIBLE < rows) tft.fillTriangle(120, 128, 124, 128, 122, 130, ST77XX_WHITE);  // more below
  }

  u8g2Fonts.setForegroundColor(ST77XX_CYAN);
  u8g2Fonts.drawUTF8(4, 144, "单击下一个 双击播放");
  u8g2Fonts.setForegroundColor(rgb565(170, 170, 170));
  u8g2Fonts.drawUTF8(4, 158, "三击删除 长按返回");
}

void openFavorites(bool fromStart) {
  ui = Ui::Favorites;
  if (fromStart) favSel = 0;
  lastUiActivity = millis();
  if (!favFsReady) {
    tft.fillScreen(ST77XX_BLACK);
    drawBlock(4, 2, "收藏功能不可用", ST77XX_YELLOW);
    delay(1500);
    goHome(nullptr);
    return;
  }
  drawFavoritesPage();
}

// A short message at the bottom of the current page, then the page is drawn again
void favToast(const char* msg, uint16_t color) {
  tft.fillRect(0, 132, 128, 28, ST77XX_BLACK);
  u8g2Fonts.setForegroundColor(color);
  drawCenteredText(msg, 150);
  delay(1500);
}

void showSavedAnimation() {
  tft.fillScreen(ST77XX_BLACK);
  const int sizes[] = {8, 12, 15, 13, 14};
  for (int i = 0; i < 5; i++) {
    tft.fillRect(14, 10, 100, 80, ST77XX_BLACK);
    drawHeart(tft, 64, 40, sizes[i], HEART_COL);
    const bool a = i % 2 == 0;
    drawSparkle(tft, 22, a ? 20 : 30, a ? 4 : 2, SPARKLE);
    drawSparkle(tft, 106, a ? 30 : 18, a ? 2 : 4, SPARKLE);
    drawSparkle(tft, 100, a ? 78 : 70, a ? 4 : 2, ST77XX_WHITE);
    if (i == 2) {
      u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
      drawCenteredText("已收藏！", 120);
    }
    delay(220);
  }
  delay(500);
}

void drawConfirmDelete() {
  const int idx = favIndexOfRow(favSel);
  if (idx < 0) return;
  tft.fillScreen(ST77XX_BLACK);
  u8g2Fonts.setForegroundColor(ST77XX_RED);
  drawCenteredText("删除这个故事？", 30);
  u8g2Fonts.setForegroundColor(ST77XX_WHITE);
  drawCenteredText(favs[idx].title, 58);
  u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
  drawCenteredText("双击 确认删除", 100);
  u8g2Fonts.setForegroundColor(ST77XX_CYAN);
  drawCenteredText("单击 取消", 120);
}

// After a story: "喜欢这个故事吗？" with a heart and a shrinking time bar
void openAskFavorite() {
  ui = Ui::AskFavorite;
  askStartedAt = millis();
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  drawHeart(tft, 64, 34, 13, HEART_COL);
  u8g2Fonts.setForegroundColor(ST77XX_WHITE);
  drawCenteredText("喜欢这个故事吗？", 90);
  u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
  drawCenteredText("双击 收藏", 112);
  u8g2Fonts.setForegroundColor(ST77XX_CYAN);
  drawCenteredText("单击 跳过", 130);
}

void serviceAskFavorite() {
  const uint32_t gone = millis() - askStartedAt;
  if (gone >= ASK_FAV_MS) {
    goHome("播放结束。准备好进行下一轮。");
    return;
  }
  static uint32_t lastBar = 0;
  if (millis() - lastBar < 100) return;
  lastBar = millis();
  const int w = 100 - (int)(100 * gone / ASK_FAV_MS);
  tft.fillRect(14, 146, 100, 4, rgb565(40, 40, 40));
  tft.fillRect(14, 146, w, 4, HEART_COL);
}

void playFavorite(int idx) {
  if (onlineState != OnlineState::Ready || WiFi.status() != WL_CONNECTED) {
    favToast("网络未连接", ST77XX_YELLOW);
    drawFavoritesPage();
    return;
  }
  File f = LittleFS.open(favPath(favs[idx].id), "r");
  favPlaying = LastStory();
  const bool ok = f && storyFromJson(f.readString(), favPlaying);
  if (f) f.close();
  if (!ok) {
    favToast("读取失败", ST77XX_RED);
    drawFavoritesPage();
    return;
  }
  Serial.println("Playing favourite: " + favPlaying.title);
  storySource = StorySource::Favorite;
  prepareStoryPages(favPlaying.title, favPlaying.text);
  computePageTimes(favPlaying.sStart, favPlaying.sDur, favPlaying.sChars);
  storyAudioUrl = favPlaying.url;
  startStoryAudio();
}

// Back to the normal screen: the card screen, or the Wi-Fi / server status screen
void goHome(const char* msg) {
  ui = Ui::Cards;
  if (onlineState != OnlineState::Ready) {
    updateOnlineState(true);
    return;
  }
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  showZones();
  updateOLED();
  if (msg) logMessage(msg);
  refreshReadyFace(true);
}

// ---------- Button actions, per screen ----------

void onButtonHold(uint32_t held) {
  if (held >= SETUP_PRESS_MS) {                 // 10 s works everywhere: Wi-Fi setup
    ui = Ui::Cards;
    runWiFiSetup(true);
    updateOnlineState(true);
    return;
  }
  if (ui != Ui::Cards) {                        // 2 s on any other page: back
    goHome(nullptr);
    return;
  }
  if (held >= FAV_PRESS_MS) {
    openFavorites(true);
  } else if (onlineState == OnlineState::Ready) {
    clearRound();
    logMessage("回合已清除");
    refreshReadyFace(true);
  }
}

void onButtonClicks(uint8_t n) {
  lastUiActivity = millis();
  switch (ui) {
    case Ui::Cards:
      if (n == 3) {
        replayLastStory();
      } else if (n == 2) {
        if (WiFi.status() == WL_CONNECTED) {
          ensureDeviceToken();
          showTokenScreen();
        }
        updateOnlineState(true);
      } else if (onlineState == OnlineState::Ready && WiFi.status() == WL_CONNECTED) {
        if (roundReady()) openModeChoice();     // "讲什么样的故事？"
      } else {
        updateOnlineState(true);
      }
      break;

    case Ui::ModeChoice:
      if (n == 1) {
        modeSel ^= 1;
        drawModeChoice();
      } else if (n == 2) {
        goHome(nullptr);                        // card screen first (messages go there)
        if (onlineState == OnlineState::Ready) {
          if (modeSel == 0) startBranchStory();
          else generateAndPlay();
        }
      }
      break;

    case Ui::BranchChoice:
      if (!branch.audioDone) break;
      if (n == 1) {
        branch.sel ^= 1;
        drawBranchChoice();
      } else if (n == 2) {
        finishBranchStory(branch.sel);
      }
      break;

    case Ui::Favorites: {
      const int rows = favRowCount();
      if (rows == 0) break;
      if (n == 1) {                             // next one (wraps to the top)
        favSel = (favSel + 1) % rows;
        drawFavoritesPage();
      } else if (n == 2) {                      // choose it
        const int idx = favIndexOfRow(favSel);
        if (idx < 0) {
          const char* err = addFavorite(lastStory);
          if (err) favToast(err, ST77XX_YELLOW);
          else showSavedAnimation();
          favSel = 0;
          drawFavoritesPage();
        } else {
          playFavorite(idx);
        }
      } else if (favIndexOfRow(favSel) >= 0) {  // triple: delete, after asking
        ui = Ui::ConfirmDelete;
        drawConfirmDelete();
      }
      break;
    }

    case Ui::ConfirmDelete:
      ui = Ui::Favorites;
      if (n == 2) {
        removeFavorite(favIndexOfRow(favSel));
        favSel = max(0, favSel - 1);
        drawFavoritesPage();
        favToast("已删除", ST77XX_WHITE);
      }
      drawFavoritesPage();
      break;

    case Ui::AskFavorite:
      if (n == 2) {
        const char* err = addFavorite(lastStory);
        if (err) {
          tft.fillRect(0, 100, 128, 60, ST77XX_BLACK);
          u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
          drawCenteredText(err, 120);
          delay(1800);
        } else {
          showSavedAnimation();
        }
      }
      goHome("播放结束。准备好进行下一轮。");
      break;
  }
}

// Hold feedback on the LEDs: 1 white = clear (2 s), 2 = favourites (5 s), 3 = Wi-Fi setup (10 s)
uint32_t waitForRelease(uint32_t pressedAt) {
  int shown = 0;
  while (digitalRead(BUTTON_PIN) == LOW) {
    const uint32_t held = millis() - pressedAt;
    const int level = held >= SETUP_PRESS_MS ? 3 : held >= FAV_PRESS_MS ? 2 : held >= LONG_PRESS_MS ? 1 : 0;
    if (level != shown) {
      shown = level;
      uint32_t c[3];
      for (int i = 0; i < 3; i++) c[i] = i < level ? Adafruit_NeoPixel::Color(255, 255, 255) : OFF;
      writeLeds(c);
    }
    delay(10);
  }
  return millis() - pressedAt;
}

// ---------- Branching stories ("我来做选择") ----------
// A single press with the cards ready asks which kind of story:
//   我来做选择 (with decisions)  or  直接听故事 (without decisions: the normal story).
// With decisions: part 1 plays up to the main event, then 小绿 asks a question with two options.
// The child presses once to switch between the options and double-presses to choose.
// The server then writes part 2 from that choice. Replay and favourites keep the whole story.

const uint32_t MODE_IDLE_MS = 30000;            // "讲什么样的故事？" closes itself after 30 s
const uint32_t CHOICE_IDLE_MS = 300000;         // the choice waits up to 5 minutes
const uint16_t OPT_COLS[2] = {rgb565(80, 180, 255), rgb565(255, 150, 0)};

// Centered across the whole screen width (for lines a bit wider than the normal text area)
void drawCenteredWide(const String& text, int baseline) {
  const int w = u8g2Fonts.getUTF8Width(text.c_str());
  u8g2Fonts.drawUTF8(max(0, ((int)tft.width() - w) / 2), baseline, text.c_str());
}

// A path that splits in two (the story can go two ways). About 24 x 26 px from (x, y).
void drawBranchIcon(int x, int y, uint16_t c) {
  const int cx = x + 12;
  tft.fillRect(cx - 1, y + 13, 3, 13, c);                                   // the path
  tft.drawLine(cx, y + 14, x + 4, y + 5, c);  tft.drawLine(cx + 1, y + 14, x + 5, y + 5, c);
  tft.drawLine(cx, y + 14, x + 20, y + 5, c); tft.drawLine(cx - 1, y + 14, x + 19, y + 5, c);
  tft.fillTriangle(x + 1, y + 1, x + 9, y + 3, x + 3, y + 9, c);            // arrow heads
  tft.fillTriangle(x + 23, y + 1, x + 15, y + 3, x + 21, y + 9, c);
}

// An open book (a story told straight through). About 24 x 20 px from (x, y).
void drawBookIcon(int x, int y, uint16_t c, uint16_t bg) {
  tft.fillRoundRect(x, y + 2, 11, 16, 2, c);
  tft.fillRoundRect(x + 13, y + 2, 11, 16, 2, c);
  for (int i = 0; i < 3; i++) {
    tft.drawFastHLine(x + 2, y + 6 + i * 4, 7, bg);
    tft.drawFastHLine(x + 15, y + 6 + i * 4, 7, bg);
  }
}

void drawModeChoice() {
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setForegroundColor(ST77XX_CYAN);
  drawCenteredWide("讲什么样的故事？", 16);
  const char* titles[2] = {"我来做选择", "直接听故事"};
  const char* subs[2]   = {"小绿会问我", "一口气讲完"};
  for (int i = 0; i < 2; i++) {
    const int y = 26 + i * 56;                  // two boxes: y 26-76 and 82-132
    const bool sel = i == modeSel;
    if (sel) tft.fillRoundRect(4, y, 120, 50, 6, ST77XX_YELLOW);
    else tft.drawRoundRect(4, y, 120, 50, 6, rgb565(110, 110, 110));
    const uint16_t iconCol = sel ? ST77XX_BLACK : (i == 0 ? CROC_GREEN : OPT_COLS[0]);
    if (i == 0) drawBranchIcon(12, y + 12, iconCol);
    else drawBookIcon(12, y + 15, iconCol, sel ? ST77XX_YELLOW : ST77XX_BLACK);
    u8g2Fonts.setForegroundColor(sel ? ST77XX_BLACK : ST77XX_WHITE);
    u8g2Fonts.drawUTF8(44, y + 22, titles[i]);
    u8g2Fonts.setForegroundColor(sel ? rgb565(90, 70, 0) : rgb565(160, 160, 160));
    u8g2Fonts.drawUTF8(44, y + 40, subs[i]);
  }
  u8g2Fonts.setForegroundColor(rgb565(170, 170, 170));
  drawCenteredWide("单击换一个 双击确定", 152);
}

void openModeChoice() {
  ui = Ui::ModeChoice;
  lastUiActivity = millis();
  drawModeChoice();
}

// The question and the two options. Before 小绿 has finished asking, nothing is selected yet.
void drawBranchChoice() {
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setForegroundColor(CROC_GREEN);
  u8g2Fonts.drawUTF8(4, 13, "小绿问你：");

  const std::vector<String> q = wrapUtf8Text(branch.question, 120);
  u8g2Fonts.setForegroundColor(ST77XX_WHITE);
  for (int i = 0; i < 3 && i < (int)q.size(); i++) {
    u8g2Fonts.drawUTF8(4, 29 + i * 14, fitDisplayLine(q[i], 120, i == 2 && q.size() > 3).c_str());
  }

  for (int i = 0; i < 2; i++) {
    const int y = 66 + i * 40;                  // two boxes: y 66-102 and 106-142
    const bool sel = branch.audioDone && i == branch.sel;
    if (sel) tft.fillRoundRect(2, y, 124, 36, 6, ST77XX_YELLOW);
    else tft.drawRoundRect(2, y, 124, 36, 6, OPT_COLS[i]);
    tft.fillCircle(15, y + 18, 8, OPT_COLS[i]); // number badge
    u8g2Fonts.setForegroundColor(ST77XX_BLACK);
    u8g2Fonts.drawUTF8(12, y + 23, i == 0 ? "1" : "2");

    const std::vector<String> lines = wrapUtf8Text(branch.options[i], 94);
    u8g2Fonts.setForegroundColor(sel ? ST77XX_BLACK : ST77XX_WHITE);
    if (lines.size() <= 1) {
      u8g2Fonts.drawUTF8(28, y + 23, lines.empty() ? "" : lines[0].c_str());
    } else {
      for (int k = 0; k < 2; k++) {
        u8g2Fonts.drawUTF8(28, y + 16 + k * 14, fitDisplayLine(lines[k], 94, k == 1 && lines.size() > 2).c_str());
      }
    }
  }
  u8g2Fonts.setForegroundColor(branch.audioDone ? ST77XX_CYAN : rgb565(160, 160, 160));
  drawCenteredWide(branch.audioDone ? "单击换一个 双击选择" : "请听小绿说……", 155);
}

// Part 1 has finished playing: now the child can choose
void openBranchChoice() {
  ui = Ui::BranchChoice;
  branch.audioDone = true;
  branch.sel = 0;
  lastUiActivity = millis();
  drawBranchChoice();
}

void choiceToast(const char* msg) {
  tft.fillRect(0, 144, 128, 16, ST77XX_BLACK);
  u8g2Fonts.setForegroundColor(ST77XX_YELLOW);
  drawCenteredWide(msg, 155);
  delay(1500);
  drawBranchChoice();
}

// The cards can make a story (otherwise says what is missing on the card screen)
bool roundReady() {
  if (uids.empty()) {
    logMessage("暂无卡片");
    return false;
  }
  const String missing = missingCategories();
  if (missing.length()) {
    logMessage("需要: " + missing);
    return false;
  }
  return true;
}

bool ensureWiFiForStory() {
  if (WiFi.status() == WL_CONNECTED) return true;
  logMessage("Wi-Fi 已断开，正在重新连接……");
  WiFi.reconnect();
  const uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) delay(200);
  if (WiFi.status() == WL_CONNECTED) return true;
  logMessage("仍处于离线状态。已保留卡片：再次按下以重试。");
  return false;
}

// A story request failed: card screen back, confused croc, red LEDs
void storyRequestFailed(const char* msg) {
  restoreCardScreen();
  logMessage(msg);
  flashLedError();
  setFace(FaceSpot::Ready, Mood::Confused, true);
}

void readTimings(JsonVariant src, std::vector<uint32_t>& st, std::vector<uint32_t>& du, std::vector<uint32_t>& ch) {
  for (JsonVariant v : src["sentence_start_ms"].as<JsonArray>()) st.push_back(v.as<uint32_t>());
  for (JsonVariant v : src["sentence_dur_ms"].as<JsonArray>())   du.push_back(v.as<uint32_t>());
  for (JsonVariant v : src["sentence_chars"].as<JsonArray>())    ch.push_back(v.as<uint32_t>());
}

// "我来做选择": part 1 + the question
void startBranchStory() {
  if (!roundReady() || !ensureWiFiForStory()) return;
  JsonDocument req;
  JsonArray arr = req["uids"].to<JsonArray>();
  for (const String& u : uids) arr.add(u);
  String body;
  serializeJson(req, body);

  Serial.println("Generating branching story, part 1...");
  startWaitingScreen(false);                    // 小绿 takes the cards and writes
  const String response = postStoryApi("/story/branch/start", body);
  stopWaitingScreen();

  JsonDocument resp;
  if (response.isEmpty() || deserializeJson(resp, response)) {
    storyRequestFailed("失败。已保留卡片：再次按下以重试，或长按按钮以清除。");
    return;
  }
  branch = BranchState();
  branch.id = resp["branch_id"] | "";
  branch.title = resp["title"] | "故事时间";
  branch.question = resp["question"] | "";
  branch.options[0] = resp["options"][0] | "";
  branch.options[1] = resp["options"][1] | "";
  branch.choiceAtMs = resp["choice_at_ms"] | 0;
  const String url = resp["audio_url"] | "";
  if (branch.id.isEmpty() || url.isEmpty() || branch.options[0].isEmpty() || branch.options[1].isEmpty()) {
    storyRequestFailed("Bad response from server");
    return;
  }
  Serial.printf("Question: %s\n  1) %s\n  2) %s\n  (asked at %u ms)\n", branch.question.c_str(),
                branch.options[0].c_str(), branch.options[1].c_str(), branch.choiceAtMs);

  prepareStoryPages(branch.title, getStoryText(resp));
  std::vector<uint32_t> sStart, sDur, sChars;
  readTimings(resp.as<JsonVariant>(), sStart, sDur, sChars);
  computePageTimes(sStart, sDur, sChars);

  clearRound();
  storySource = StorySource::BranchPart1;
  storyAudioUrl = url;
  startStoryAudio();
}

// The child chose option `choice` (0 or 1): part 2
void finishBranchStory(int choice) {
  if (WiFi.status() != WL_CONNECTED) {
    choiceToast("网络未连接");
    return;
  }
  JsonDocument req;
  req["branch_id"] = branch.id;
  req["choice"] = choice;
  String body;
  serializeJson(req, body);

  Serial.printf("Child chose %d: %s\n", choice + 1, branch.options[choice].c_str());
  startWaitingScreen(true);                     // 小绿 writes, following the choice
  const String response = postStoryApi("/story/branch/finish", body);
  stopWaitingScreen();

  JsonDocument resp;
  String url;
  if (!response.isEmpty() && !deserializeJson(resp, response)) url = resp["audio_url"] | "";
  if (url.isEmpty()) {                          // back to the choice: double press tries again
    flashLedError();
    drawBranchChoice();
    choiceToast("失败了，再双击试试");
    return;
  }

  // Replay and favourites keep the whole story (part 1 + part 2) as one
  JsonVariant full = resp["full"];
  const String fullUrl = full.isNull() ? String("") : String(full["audio_url"] | "");
  std::vector<uint32_t> fs, fd, fc;
  if (fullUrl.length()) {
    readTimings(full, fs, fd, fc);
    lastStory = {branch.title, String(full["story"] | ""), fullUrl, fs, fd, fc};
  } else {                                      // (part 1 audio was gone on the server: keep part 2)
    readTimings(resp.as<JsonVariant>(), fs, fd, fc);
    lastStory = {branch.title, getStoryText(resp), url, fs, fd, fc};
  }
  saveLastStory();

  std::vector<uint32_t> sStart, sDur, sChars;
  readTimings(resp.as<JsonVariant>(), sStart, sDur, sChars);
  prepareStoryPages(branch.title, getStoryText(resp));
  computePageTimes(sStart, sDur, sChars);
  ui = Ui::Cards;
  storySource = StorySource::BranchPart2;
  storyAudioUrl = url;
  startStoryAudio();
}

void generateAndPlay() {
  if (!roundReady() || !ensureWiFiForStory()) return;

  Serial.println("Generating story...");
  startWaitingScreen();                        // Little Green takes the cards and writes (own task)
  String response = requestStory(uids);
  stopWaitingScreen();                         // the screen belongs to loop() again
  if (response.isEmpty()) {
    restoreCardScreen();
    logMessage("失败。已保留卡片：再次按下以重试，或长按按钮以清除。");
    flashLedError();
    setFace(FaceSpot::Ready, Mood::Confused, true);
    return;
  }

  JsonDocument resp;
  if (deserializeJson(resp, response)) {
    restoreCardScreen();
    logMessage("Bad response from server");
    flashLedError();
    setFace(FaceSpot::Ready, Mood::Confused, true);
    return;
  }
  String title = resp["title"] | "故事时间";
  String url = resp["audio_url"] | "";
  String storyText = getStoryText(resp);
  if (url.length() == 0) {
    restoreCardScreen();
    logMessage("Server sent no audio_url");
    flashLedError();
    setFace(FaceSpot::Ready, Mood::Confused, true);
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
  lastStory = {title, storyText, url, sStart, sDur, sChars};   // for the triple-press replay
  storySource = StorySource::New;
  saveLastStory();
  Serial.printf("%d sentences, %d pages:", (int)sStart.size(), (int)pageStartMs.size());
  for (uint32_t t : pageStartMs) Serial.printf(" %u", t);
  Serial.println(" (ms)");

  clearRound();
  storyAudioUrl = url;
  startStoryAudio();
}

bool storyServerResponds() {
  HTTPClient http;
  if (!beginHttp(http, String(SERVER_BASE) + "/healthz")) return false;
  http.setConnectTimeout(3200);
  http.setTimeout(4000);
  const int code = http.GET();
  JsonDocument health;
  const bool ok = code == 200 && !deserializeJson(health, http.getString()) && (health["ok"] | false);
  http.end();
  return ok;
}

void showConnectionScreen(OnlineState state) {
  if (!oledReady) return;
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  if (state == OnlineState::Ready) {
    showZones();
    logMessage("服务器已连接，可以刷卡。");
    refreshReadyFace(true);
    return;
  }
  // Big face on top (lines 0-3), text below
  setFace(FaceSpot::Status, state == OnlineState::WiFiDown ? Mood::Sleepy : Mood::Confused, true);
  if (state == OnlineState::WiFiDown) {
    drawBlock(4, 1, "无线网络未连接", ST77XX_WHITE);
    drawBlock(5, 2, "长按操作键 10 秒\n开启盒子热点", ST77XX_CYAN);
    drawBlock(7, 2, "手机连接盒子热点\n再选家里的 Wi-Fi", ST77XX_WHITE);
    return;
  }
  if (state == OnlineState::NotEnrolled) {
    drawBlock(4, 2, "云服务可用\n设备尚未登记", ST77XX_YELLOW);
  } else {
    drawBlock(4, 2, "Wi-Fi 已连接\n云服务未连接", ST77XX_YELLOW);
  }
  drawBlock(6, 2, "短按两下\n查看设备令牌", ST77XX_WHITE);
  drawBlock(8, 2, "短按重试\n长按 10 秒配网", ST77XX_CYAN);
}

void updateOnlineState(bool showAlways) {
  const bool wifiUp = WiFi.status() == WL_CONNECTED;
  if (!showAlways) {
    if (!wifiUp && onlineState == OnlineState::WiFiDown) return;
    if (wifiUp && onlineState != OnlineState::WiFiDown &&
        millis() - lastLinkCheck < (onlineState == OnlineState::Ready ? 30000U : 15000U)) return;
  }
  OnlineState next = OnlineState::WiFiDown;
  if (wifiUp) {
    ensureDeviceToken();
    if (!storyServerResponds()) {
      next = OnlineState::ServerDown;
    } else if (fetchCards()) {
      next = OnlineState::Ready;
    } else {
      next = (cardFetchCode == 401 || cardFetchCode == 403) ? OnlineState::NotEnrolled : OnlineState::ServerDown;
    }
  }
  lastLinkCheck = millis();
  if (next != onlineState || showAlways) {
    onlineState = next;
    showConnectionScreen(onlineState);
  }
}


// ---------- Status LEDs ----------

// What should the LEDs show right now? Checked in this order: error first, then Wi-Fi, then cards.
LedState currentLedState() {
  if (storyAudio.phase == StoryAudioPhase::Failed) return LedState::Error;
  if ((int32_t)(ledErrorUntil - millis()) > 0) return LedState::Error;
  if (WiFi.status() != WL_CONNECTED || onlineState == OnlineState::WiFiDown) return LedState::NeedNetwork;
  if (onlineState != OnlineState::Ready) return LedState::Error;       // server down or box not registered
  if (storyAudio.phase == StoryAudioPhase::Buffering ||
      storyAudio.phase == StoryAudioPhase::Playing) return LedState::Normal;
  if (ui != Ui::Cards) return LedState::Normal;                          // choice / favourites pages
  if (uids.empty() || missingCategories().length()) return LedState::NeedCard;
  return LedState::Normal;                                             // cards ready: press the button
}

// The three colors for a state. blinkOn = false gives the "off" half of a blink.
void ledColors(LedState s, bool blinkOn, uint32_t c[3]) {
  c[0] = c[1] = c[2] = OFF;
  switch (s) {
    case LedState::Normal:      c[LED_OK] = GREEN; break;                       // steady
    case LedState::NeedNetwork: c[LED_NETWORK] = blinkOn ? BLUE : OFF; break;
    case LedState::NeedCard:    c[LED_CARD] = blinkOn ? ORANGE : OFF; break;
    case LedState::Error:       if (blinkOn) c[0] = c[1] = c[2] = RED; break;
  }
}

uint32_t ledShown[3] = {1, 1, 1};   // what the strip shows now (1 = unknown, forces the first update)

// Send colors to the strip only when they change: leds.show() briefly blocks,
// so calling it on every loop could make the audio stutter.
void writeLeds(const uint32_t c[3]) {
  if (c[0] == ledShown[0] && c[1] == ledShown[1] && c[2] == ledShown[2]) return;
  for (int i = 0; i < LED_COUNT; i++) {
    leds.setPixelColor(i, c[i]);
    ledShown[i] = c[i];
  }
  leds.show();
}

void updateLeds() {
  static uint32_t lastCheck = 0;
  const uint32_t now = millis();
  if (now - lastCheck < 50) return;            // 20 checks a second is plenty
  lastCheck = now;
  uint32_t c[3];
  ledColors(currentLedState(), (now / LED_BLINK_MS) % 2 == 0, c);
  writeLeds(c);
}

// Before something that blocks (Wi-Fi connect, setup hotspot, story request) loop() stops running,
// so blinking would freeze half-way. Show the state steadily instead.
void showLedsNow(LedState s) {
  uint32_t c[3];
  ledColors(s, true, c);
  writeLeds(c);
}

void flashLedError() {
  ledErrorUntil = millis() + LED_ERROR_MS;
  showLedsNow(LedState::Error);
}

// ---------- Waiting screen: Little Green takes the cards one by one and writes the story ----------
// It runs as a separate FreeRTOS task while requestStory() waits for the server.
// Only this task draws on the screen while it runs; it is always stopped before loop() draws again.

struct WaitCard { String name; String cat; };
std::vector<WaitCard> waitCards;                 // copy of this round's cards, read by the task
TaskHandle_t waitTask = nullptr;
volatile bool waitStop = false;
volatile bool waitDone = true;
GFXcanvas16* scene = nullptr;                    // 128 x 112, drawn off-screen then copied
U8G2_FOR_ADAFRUIT_GFX u8g2Scene;                 // Chinese text inside the scene buffer
const int SCENE_W = 128, SCENE_H = 112;
const uint32_t WAIT_FRAME_MS = 120;
const uint32_t PROMPT_MS = 6000;
const char* waitStatus = "小绿正在写故事";         // text under the picture while writing
const char* waitFirstPrompt = nullptr;            // shown before the random prompts

const uint16_t PAGE_COL   = rgb565(250, 240, 210);
const uint16_t COVER_COL  = rgb565(150, 90, 40);
const uint16_t WRITE_COL  = rgb565(50, 50, 140);
const uint16_t CARD_EDGE  = rgb565(130, 130, 130);

// Things for the kid to think about while waiting (changes every 6 s)
const char* const WAIT_PROMPTS[] = {
  "猜一猜：故事里谁会出现？",
  "闭上眼睛，想象故事发生在哪里",
  "你最喜欢哪张卡片？为什么？",
  "如果你是主角，你会怎么做？",
  "小绿在想：故事要怎么开头呢？",
  "猜猜看：故事最后会怎么样？",
  "你觉得主角会交到新朋友吗？",
  "深呼吸三次，故事马上就来",
  "想一想：故事里会有什么声音？",
  "等一下讲给爸爸妈妈听吧",
  "小绿说：好故事值得等待哦",
  "你想给这个故事起什么名字？",
  "猜猜：故事里是下雨还是晴天？",
  "动动手指，从一数到十吧",
  "听完故事，可以画一幅画哦",
  "如果故事里有魔法，会是什么魔法？",
  "坐好坐好，耳朵准备听故事啦",
  "你能学一学小动物的叫声吗？",
};
const int WAIT_PROMPT_COUNT = sizeof(WAIT_PROMPTS) / sizeof(WAIT_PROMPTS[0]);

uint16_t catColor(const String& cat) {
  if (cat == "character") return rgb565(255, 120, 160);
  if (cat == "location")  return rgb565(90, 200, 110);
  if (cat == "event")     return rgb565(255, 190, 40);
  if (cat == "item")      return rgb565(80, 180, 255);
  return rgb565(170, 170, 170);
}

// A small story card (22 x 28): colored band and an icon for its category
void drawCard(Adafruit_GFX& g, int x, int y, const String& cat, bool glow) {
  const uint16_t c = catColor(cat);
  if (glow) g.drawRoundRect(x - 2, y - 2, 26, 32, 5, SPARKLE);
  g.fillRoundRect(x, y, 22, 28, 3, ST77XX_WHITE);
  g.drawRoundRect(x, y, 22, 28, 3, CARD_EDGE);
  g.fillRect(x + 1, y + 1, 20, 6, c);
  const int cx = x + 11, cy = y + 18;
  if (cat == "character") {                       // a little person
    g.fillCircle(cx, cy - 4, 3, c);
    g.fillRoundRect(cx - 4, cy, 9, 6, 2, c);
  } else if (cat == "location") {                 // a house
    g.fillTriangle(cx - 6, cy - 1, cx + 6, cy - 1, cx, cy - 7, c);
    g.fillRect(cx - 4, cy - 1, 9, 7, c);
  } else if (cat == "event") {                    // a star
    drawSparkle(g, cx, cy, 5, c);
    g.fillRect(cx - 1, cy - 1, 3, 3, c);
  } else if (cat == "item") {                     // a gift
    g.fillRect(cx - 5, cy - 3, 11, 9, c);
    g.drawFastVLine(cx, cy - 3, 9, ST77XX_WHITE);
    g.drawFastHLine(cx - 5, cy, 11, ST77XX_WHITE);
  }
}

void drawCardBack(Adafruit_GFX& g, int x, int y) {
  g.fillRoundRect(x, y, 22, 28, 3, CROC_GREEN);
  g.drawRoundRect(x, y, 22, 28, 3, ST77XX_WHITE);
  g.drawRoundRect(x + 3, y + 3, 16, 22, 2, rgb565(90, 160, 60));
}

// The open book: two pages, 3 lines each = 6 "slots"
const int BOOK_X = 5, BOOK_Y = 52, BOOK_W = 118, BOOK_H = 44;
int slotX(int slot) { return BOOK_X + 3 + (slot / 3) * (BOOK_W / 2 + 1); }
int slotBaseline(int slot) { return BOOK_Y + 13 + (slot % 3) * 14; }
const int SLOT_W = BOOK_W / 2 - 7;

void drawBook(Adafruit_GFX& g) {
  g.fillRoundRect(BOOK_X - 3, BOOK_Y - 2, BOOK_W + 6, BOOK_H + 6, 4, COVER_COL);
  g.fillRect(BOOK_X, BOOK_Y, BOOK_W / 2 - 1, BOOK_H, PAGE_COL);
  g.fillRect(BOOK_X + BOOK_W / 2 + 1, BOOK_Y, BOOK_W / 2 - 1, BOOK_H, PAGE_COL);
  g.drawFastVLine(BOOK_X + BOOK_W / 2, BOOK_Y, BOOK_H, rgb565(110, 60, 25));
}

// Shorten text to fit a width, cutting only between whole UTF-8 characters
String sceneFit(String text, int width) {
  if (u8g2Scene.getUTF8Width(text.c_str()) <= width) return text;
  while (text.length() && u8g2Scene.getUTF8Width((text + "..").c_str()) > width) {
    size_t end = text.length() - 1;
    while (end > 0 && ((uint8_t)text[end] & 0xC0) == 0x80) --end;
    text.remove(end);
  }
  return text + "..";
}

void drawSlotName(int slot, const String& name) {
  u8g2Scene.setForegroundColor(WRITE_COL);
  u8g2Scene.drawUTF8(slotX(slot), slotBaseline(slot), sceneFit(name, SLOT_W).c_str());
}

// "Handwriting": a wavy line, len pixels long
void drawScribble(int slot, int len) {
  const int x0 = slotX(slot), y0 = slotBaseline(slot) - 4;
  for (int x = 0; x + 3 <= len && x + 3 <= SLOT_W; x += 3) {
    const int a = (x / 3) % 2 ? -2 : 2;
    scene->drawLine(x0 + x, y0 + a, x0 + x + 3, y0 - a, WRITE_COL);
  }
}

void drawPencil(int tipX, int tipY) {
  const uint16_t wood = rgb565(255, 200, 40);
  scene->drawLine(tipX + 1, tipY - 2, tipX + 8, tipY - 11, wood);
  scene->drawLine(tipX + 2, tipY - 2, tipX + 9, tipY - 11, wood);
  scene->drawLine(tipX + 3, tipY - 2, tipX + 10, tipY - 11, wood);
  scene->fillCircle(tipX + 10, tipY - 12, 2, CHEEK);          // eraser
  scene->drawLine(tipX, tipY, tipX + 2, tipY - 2, INK);       // lead
}

void drawSceneStatus(const char* text, uint32_t t) {
  u8g2Scene.setForegroundColor(ST77XX_CYAN);
  const int w = u8g2Scene.getUTF8Width(text);
  const int x = (SCENE_W - w - 14) / 2;
  u8g2Scene.drawUTF8(x, SCENE_H - 3, text);
  for (uint32_t i = 0; i < (t / 3) % 4; i++) scene->fillCircle(x + w + 3 + i * 4, SCENE_H - 5, 1, ST77XX_CYAN);
}

// Draw frame t of the scene. Everything is worked out from t, so frames never get out of step.
void drawWaitScene(uint32_t t) {
  const int n = (int)waitCards.size();
  const int PER = 17;                                          // frames per card (~2 s)
  scene->fillScreen(ST77XX_BLACK);

  if ((int)t < n * PER) {
    // ----- Part 1: take each card from the pile and put it in the book -----
    const int i = t / PER, lf = t % PER;
    Mood mood = lf < 3 ? Mood::Curious : (lf < 9 ? Mood::Wow : Mood::Happy);
    drawFace(*smallFace, mood, lf < 3 ? 2 : lf % 2);           // curious frame 2 = looking right
    scene->drawRGBBitmap(-14, 4, smallFace->getBuffer(), smallFace->width(), smallFace->height());

    // the pile (backs) with the next card on top
    const int left = n - i - (lf >= 3 ? 1 : 0);
    for (int j = min(left, 3) - 1; j >= 1; j--) drawCardBack(*scene, 100 + j * 2, 10 - j * 2);
    if (lf >= 3 && left > 0) drawCardBack(*scene, 100, 10);

    drawBook(*scene);
    for (int s = 0; s < i; s++) drawSlotName(s, waitCards[s].name);

    const String& cat = waitCards[i].cat;
    const int mouthX = 62, mouthY = 18;
    const int slotCardX = slotX(i) + 16, slotCardY = BOOK_Y + 4;
    if (lf < 3) {                                              // card glows on the pile
      drawCard(*scene, 100, 10, cat, lf % 2 == 0);
    } else if (lf < 7) {                                       // flies to his mouth
      const float u = (lf - 2) / 4.0f;
      drawCard(*scene, 100 + (int)((mouthX - 100) * u), 10 + (int)((mouthY - 10) * u), cat, false);
    } else if (lf < 9) {                                       // he holds it
      drawCard(*scene, mouthX, mouthY, cat, false);
    } else if (lf < 14) {                                      // into the book
      const float u = (lf - 8) / 5.0f;
      drawCard(*scene, mouthX + (int)((slotCardX - mouthX) * u), mouthY + (int)((slotCardY - mouthY) * u), cat, false);
    } else {                                                   // its name is written in the book
      drawSlotName(i, waitCards[i].name);
      if (lf < 16) drawSparkle(*scene, slotX(i) + SLOT_W - 2, slotBaseline(i) - 10, lf == 14 ? 4 : 2, SPARKLE);
    }
    drawSceneStatus("小绿在拿卡片", t);
    return;
  }

  // ----- Part 2: write the story, line by line; turn the page when it is full -----
  const uint32_t wt = t - n * PER;
  const int LINE_FR = 8, FLIP_FR = 4, CYCLE = FLIP_FR + 6 * LINE_FR;
  const int firstLines = 6 - min(n, 6);                       // free lines after the card names
  int line = 0, prog = 0, flip = -1;
  bool namesShown = false;
  if (wt < (uint32_t)(firstLines * LINE_FR)) {
    namesShown = true;
    line = min(n, 6) + wt / LINE_FR;
    prog = wt % LINE_FR;
  } else {
    const int c = (wt - firstLines * LINE_FR) % CYCLE;
    if (c < FLIP_FR) { flip = c; line = 6; }
    else { line = (c - FLIP_FR) / LINE_FR; prog = (c - FLIP_FR) % LINE_FR; }
  }

  drawFace(*smallFace, Mood::Thinking, (t / 3) % 4);
  scene->drawRGBBitmap(-14, 4, smallFace->getBuffer(), smallFace->width(), smallFace->height());
  drawBook(*scene);

  if (flip >= 0) {                                             // page turning: full pages, a page sweeps over
    for (int s = 0; s < 6; s++) drawScribble(s, SLOT_W);
    const int spine = BOOK_X + BOOK_W / 2;
    const int edge = BOOK_X + BOOK_W - 1 - (flip + 1) * (BOOK_W / 2) / FLIP_FR;
    scene->fillRect(spine + 1, BOOK_Y, max(1, edge - spine), BOOK_H, PAGE_COL);
    scene->drawFastVLine(edge, BOOK_Y, BOOK_H, rgb565(200, 180, 140));
  } else {
    if (namesShown) for (int s = 0; s < min(n, 6); s++) drawSlotName(s, waitCards[s].name);
    for (int s = namesShown ? min(n, 6) : 0; s < line; s++) drawScribble(s, SLOT_W);
    const int len = (prog + 1) * SLOT_W / LINE_FR;
    drawScribble(line, len);
    drawPencil(slotX(line) + min(len, SLOT_W), slotBaseline(line) - 4);
  }
  drawSceneStatus(waitStatus, t);
}

void waitingTask(void*) {
  uint32_t t = 0;
  int prompt = esp_random() % WAIT_PROMPT_COUNT;
  uint32_t nextPrompt = millis();
  const char* first = waitFirstPrompt;
  while (!waitStop) {
    drawWaitScene(t++);
    tft.drawRGBBitmap(0, 0, scene->getBuffer(), SCENE_W, SCENE_H);

    if ((int32_t)(millis() - nextPrompt) >= 0) {               // new prompt under the picture
      if (first) {
        drawBlock(8, 3, first, ST77XX_WHITE);
        first = nullptr;
      } else {
        drawBlock(8, 3, WAIT_PROMPTS[prompt], ST77XX_WHITE);
        prompt = (prompt + 1) % WAIT_PROMPT_COUNT;
      }
      nextPrompt = millis() + PROMPT_MS;
    }

    // green LED "breathes" slowly
    const float phase = (millis() % 2400) / 2400.0f;
    const uint8_t level = 30 + (uint8_t)(225 * (0.5f - 0.5f * cosf(phase * 2 * PI)));
    leds.setPixelColor(LED_OK, Adafruit_NeoPixel::Color(0, level, 0));
    leds.setPixelColor(LED_NETWORK, OFF);
    leds.setPixelColor(LED_CARD, OFF);
    leds.show();

    vTaskDelay(pdMS_TO_TICKS(WAIT_FRAME_MS));
  }
  waitDone = true;
  vTaskDelete(nullptr);
}

// continuing = true for part 2 of a branching story: no cards, straight to writing
void startWaitingScreen(bool continuing) {
  if (!oledReady || !smallFace || !smallFace->getBuffer()) return;
  if (!scene) {
    scene = new GFXcanvas16(SCENE_W, SCENE_H);
    if (scene->getBuffer()) {
      u8g2Scene.begin(*scene);
      u8g2Scene.setFont(u8g2_font_wqy12_t_gb2312);
      u8g2Scene.setFontMode(1);
    }
  }
  if (!scene->getBuffer()) return;

  waitCards.clear();
  waitStatus = continuing ? "按你的选择写故事" : "小绿正在写故事";
  waitFirstPrompt = continuing ? "你的选择会让故事怎么样呢？" : nullptr;
  if (!continuing) for (const String& u : uids) {
    if (waitCards.size() >= 6) break;                          // the book has room for 6 names
    auto it = cardInfo.find(u);
    waitCards.push_back({labelFor(u), it != cardInfo.end() ? it->second.cat : String("")});
  }

  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  waitStop = false;
  waitDone = false;
  if (xTaskCreatePinnedToCore(waitingTask, "waiting", 8192, nullptr, 1, &waitTask, 1) != pdPASS) {
    waitDone = true;
    waitTask = nullptr;
  }
}

// Stop the animation and wait until its last frame is finished (so the screen is free again)
void stopWaitingScreen() {
  if (!waitTask) return;
  waitStop = true;
  const uint32_t start = millis();
  while (!waitDone && millis() - start < 1000) delay(5);
  waitTask = nullptr;
  for (int i = 0; i < 3; i++) ledShown[i] = 1;                 // let updateLeds() set the LEDs again
}

// After a failed request: put the card screen back
void restoreCardScreen() {
  faceSpot = FaceSpot::None;
  tft.fillScreen(ST77XX_BLACK);
  showZones();
  updateOLED();
}



void setup() {
  Audio::audio_info_callback = my_audio_info;
  Serial.begin(115200);

  // LEDs first, so they can show the start-up steps
  leds.begin();
  leds.setBrightness(LED_BRIGHTNESS);
  leds.clear();
  leds.show();

  delay(2000);

  SPI.begin(TFT_SCK, -1, TFT_MOSI, TFT_CS);
  tft.initR(INITR_BLACKTAB);       // if the edges look wrong, try INITR_GREENTAB or INITR_REDTAB
  tft.setRotation(0);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setTextWrap(false);
  u8g2Fonts.begin(tft);
  u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
  u8g2Fonts.setFontMode(1);
  bigFace = new GFXcanvas16(FACE_W, BIG_FACE_H);      // drawn off-screen, then copied: no flicker
  smallFace = new GFXcanvas16(FACE_W, SMALL_FACE_H);
  oledReady = true;
  showSplash();                                       // croc logo + "ALL FOR ONE"
  tft.fillScreen(ST77XX_BLACK);
  showZones();

  Serial.println("ESP32-S3 started");
  Serial.printf("PSRAM: %d bytes\n", (int)ESP.getPsramSize());
  pinMode(BUTTON_PIN, INPUT_PULLUP);



  nfc1.begin();
  nfc2.begin();
  if (!nfc1.getFirmwareVersion()) {
    logMessage("Reader 1 not found - check wiring/mode");
    blinkErrorForever();
  }
  nfc1.SAMConfig();

  if (!nfc2.getFirmwareVersion()) {
    logMessage("Reader 2 not found - check wiring/mode");
    blinkErrorForever();
  }
  nfc2.SAMConfig();
  Serial.println("Both readers ready");

  loadSettings();
  loadLastStory();
  initFavorites();
  audioOutputReady = audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  Serial.printf("[story audio] I2S pinout: %s\n", audioOutputReady ? "OK" : "failed");
  audio.setVolume(VOLUME);
  runWiFiSetup(false);
  updateOnlineState(true);
}

// A reader is missing: nothing else can work, so blink all three red until the box is restarted.
void blinkErrorForever() {
  while (true) {
    showLedsNow(LedState::Error);
    delay(LED_BLINK_MS);
    uint32_t off[3] = {OFF, OFF, OFF};
    writeLeds(off);
    delay(LED_BLINK_MS);
  }
}

void loop() {
  vTaskDelay(1);
  audio.loop();
  updateLeds();

  // Stay on the story screen while audio buffers or plays. On error, keep
  // the story and its URL so a short press retries only the audio.
  if (storyAudio.phase == StoryAudioPhase::Buffering ||
      storyAudio.phase == StoryAudioPhase::Playing) {
    serviceStoryAudio();
    return;
  }
  animateFace();

  // Count quick presses; act once no further press comes within DOUBLE_PRESS_MS.
  // What 1 / 2 / 3 presses and holds do depends on the page (see onButtonClicks / onButtonHold).
  static uint8_t clicks = 0;
  static uint32_t lastReleaseAt = 0;
  if (digitalRead(BUTTON_PIN) == LOW) {
    const uint32_t pressedAt = millis();
    delay(BUTTON_DEBOUNCE_MS);
    if (digitalRead(BUTTON_PIN) != LOW) return;
    const uint32_t held = waitForRelease(pressedAt);
    lastUiActivity = millis();
    if (storyAudio.phase == StoryAudioPhase::Failed) {
      clicks = 0;
      if (held < LONG_PRESS_MS) {
        startStoryAudio();                     // retry the audio
        return;
      }
      returnToCards(false);
      if (held < SETUP_PRESS_MS) return;
    }
    if (held >= LONG_PRESS_MS) {
      clicks = 0;
      onButtonHold(held);
    } else {
      const bool quick = clicks > 0 && pressedAt - lastReleaseAt <= DOUBLE_PRESS_MS;
      clicks = quick ? min(clicks + 1, 3) : 1;
      lastReleaseAt = millis();
    }
    return;
  }
  if (storyAudio.phase == StoryAudioPhase::Failed) return;
  if (clicks > 0) {
    if (millis() - lastReleaseAt <= DOUBLE_PRESS_MS) return;   // maybe another press is coming
    const uint8_t n = clicks;
    clicks = 0;
    onButtonClicks(n);
    return;
  }

  // Pages other than the card screen: no card reading, close themselves when left alone
  if (ui == Ui::AskFavorite) {
    serviceAskFavorite();
    return;
  }
  if (ui != Ui::Cards) {
    const uint32_t idle = ui == Ui::BranchChoice ? CHOICE_IDLE_MS
                        : ui == Ui::ModeChoice   ? MODE_IDLE_MS : FAV_IDLE_MS;
    if (millis() - lastUiActivity > idle) goHome(nullptr);
    return;
  }

  updateOnlineState(false);
  if (onlineState != OnlineState::Ready) return;
  String uid1 = readUid(nfc1);
  if (uid1 != "") addCard(uid1, 1);
  String uid2 = readUid(nfc2);
  if (uid2 != "") addCard(uid2, 2);
}