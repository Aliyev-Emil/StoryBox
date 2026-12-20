#include <WiFi.h>
#include <Audio.h>

#define I2S_BCLK 15
#define I2S_LRC  16
#define I2S_DOUT 7

const char* WIFI_SSID = "your-wifi-name";
const char* WIFI_PASS = "your-wifi-password";
const char* AUDIO_URL = "http://10.255.213.20:8080/story.mp3";

Audio audio;

void my_audio_info(Audio::msg_t m) {
  Serial.printf("%s: %s\n", m.s, m.msg);
}

void setup() {
  Audio::audio_info_callback = my_audio_info;
  Serial.begin(115200);
  delay(2000);
  Serial.printf("PSRAM: %d bytes\n", ESP.getPsramSize());

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.println("\nWiFi OK, IP: " + WiFi.localIP().toString());

  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  audio.setVolume(15);
  audio.connecttohost(AUDIO_URL);
}

void loop() {
  vTaskDelay(1);
  audio.loop();

  static uint32_t lastTry = 0;
  if (!audio.isRunning() && millis() - lastTry > 4000) {
    lastTry = millis();
    Serial.println("Playing again...");
    audio.connecttohost(AUDIO_URL);
  }
}