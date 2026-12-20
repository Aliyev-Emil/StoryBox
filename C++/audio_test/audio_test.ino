#include <ESP_I2S.h>

  #define I2S_BCLK 15
  #define I2S_LRC  16
  #define I2S_DOUT 7

I2SClass i2s;

void setup() {
  Serial.begin(115200);
  delay(2000);
  i2s.setPins(I2S_BCLK, I2S_LRC, I2S_DOUT);
  if (!i2s.begin(I2S_MODE_STD, 16000, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("I2S init failed");
    while (1) delay(1000);
  }
  Serial.println("Playing 440 Hz beep...");
}

void loop() {
  static float phase = 0;
  int16_t buf[256];                          // 128 stereo samples
  for (int i = 0; i < 128; i++) {
    int16_t s = (int16_t)(sin(phase) * 3000);  // low volume
    phase += 2 * PI * 440 / 16000;
    if (phase > 2 * PI) phase -= 2 * PI;
    buf[2 * i] = s;
    buf[2 * i + 1] = s;
  }
  i2s.write((uint8_t*)buf, sizeof(buf));
}