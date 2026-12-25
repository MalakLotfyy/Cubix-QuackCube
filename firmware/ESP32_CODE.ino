#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <Preferences.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ===================== 1. HARDWARE & CALIBRATION =====================
const int SDA_PIN = 8, SCL_PIN = 9;
const uint8_t MPU_ADDR = 0x68;
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
Preferences prefs;

// Screen rotation per mode (0=0°, 1=90° CW, 2=180°, 3=270° CW).
// If Idle is upside-down -> change to 2, 1, 3.
// If only Study & Chill are upside-down -> swap ROT_STUDY and ROT_CHILL.
const uint8_t ROT_IDLE  = 0;  // Horizontal 128x64
const uint8_t ROT_STUDY = 3;  // Vertical   64x128 (right side down)
const uint8_t ROT_CHILL = 1;  // Vertical   64x128 (left side down)

// Calibrated from your physical cube's MPU6050 readings
const float REF[3][3] = {
  { 0.0f,  1.0f,  0.0f },  // Mode 0: Idle  (measured +0.02, +1.01,  0.00)
  { 0.0f,  0.0f, -1.0f },  // Mode 1: Study (measured -0.04, -0.01, -1.00)
  { 0.0f,  0.0f,  1.0f }   // Mode 2: Chill (measured +0.04, +0.02, +1.02)
};

const float ENTER_DOT         = 0.82f;
const float MAX_GYRO_DPS      = 30.0f;
const unsigned long STABLE_MS = 500;

// ===================== 2. 8x8 PIXEL ICONS (PROGMEM) =====================
const uint8_t ICO_FEELS[] PROGMEM = {
  0b00111100, 0b01000010, 0b10100101, 0b10000001,
  0b10100101, 0b10011001, 0b01000010, 0b00111100
};
const uint8_t ICO_HUMID[] PROGMEM = {
  0b00010000, 0b00010000, 0b00111000, 0b01111100,
  0b11111110, 0b11101110, 0b01111100, 0b00111000
};
const uint8_t ICO_WIND[] PROGMEM = {
  0b00001100, 0b00000010, 0b11111100, 0b00000000,
  0b01111110, 0b00000001, 0b11110010, 0b00000100
};
const uint8_t ICO_RAIN[] PROGMEM = {
  0b00100100, 0b01001000, 0b00010010, 0b00100100,
  0b01001000, 0b00010010, 0b00100100, 0b01001000
};
const uint8_t ICO_PRESS[] PROGMEM = {
  0b00011000, 0b00011000, 0b00011000, 0b00011000,
  0b11111111, 0b01111110, 0b00111100, 0b00011000
};
const uint8_t ICO_VIS[] PROGMEM = {
  0b00000000, 0b00111100, 0b01000010, 0b10011001,
  0b10011001, 0b01000010, 0b00111100, 0b00000000
};
const uint8_t ICO_NOTE[] PROGMEM = {
  0b00011111, 0b00010001, 0b00010001, 0b00010001,
  0b01110011, 0b11110111, 0b01100110, 0b00000000
};

// ===================== 3. APP STATE =====================
enum Theme { T_CLOCK = 0, T_EYE = 1, T_TODO = 2, T_WEATHER = 3 };

int curMode = 0, candidate = -1, sentFace = -1;
unsigned long since = 0;
Theme theme = T_EYE;
bool dirty = true;

// Gyro zero-motion bias (measured automatically on boot)
float gxBias = 0.0f, gyBias = 0.0f, gzBias = 0.0f;

// Study Mode state
String timeStr = "--:--";
String state   = "IDLE";
String blocked = "0";
String mood    = "";

// Chill Mode (Spotify) state
String song         = "Waiting for Spotify";
int songElapsedSec  = 0;
int songDurationSec = 0;
bool songPlaying    = false;

// Idle Mode state
String todo = "";
struct WeatherData {
  bool valid     = false;
  String temp    = "--";
  String feels   = "--";
  String humid   = "--%";
  String wind    = "--km";
  String rain    = "--%";
  String press   = "----hPa";
  String vis     = "--km";
  String desc    = "SYNCING";
} wData;

int clockBaseMin = -1;
unsigned long clockSyncMs = 0;

// Eye animation state
float px = 0, py = 0, tx = 0, ty = 0;
unsigned long nextLook = 0, nextBlink = 0, blinkEnd = 0;
unsigned long lastAnim = 0, lastSensor = 0;

// Non-blocking serial line buffer
char rxBuf[140];
uint8_t rxLen = 0;

// ===================== 4. MPU6050 DRIVER =====================
int16_t readInt16() {
  uint8_t hi = Wire.read();
  uint8_t lo = Wire.read();
  return (int16_t)((hi << 8) | lo);
}

bool readImuRaw(float &ax, float &ay, float &az, float &gx, float &gy, float &gz) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(MPU_ADDR, (uint8_t)14) < 14) return false;

  ax = readInt16() / 16384.0f;
  ay = readInt16() / 16384.0f;
  az = readInt16() / 16384.0f;
  (void)readInt16();  // skip temperature
  gx = readInt16() / 131.0f;
  gy = readInt16() / 131.0f;
  gz = readInt16() / 131.0f;
  return true;
}

void calibrateGyroBias() {
  float sx = 0, sy = 0, sz = 0;
  int good = 0;
  for (int i = 0; i < 40; i++) {
    float ax, ay, az, gx, gy, gz;
    if (readImuRaw(ax, ay, az, gx, gy, gz)) {
      sx += gx; sy += gy; sz += gz;
      good++;
    }
    delay(3);
  }
  if (good > 0) {
    float bx = sx / good, by = sy / good, bz = sz / good;
    // Only accept bias if cube was sitting reasonably still at power-on
    if (fabsf(bx) < 25.0f && fabsf(by) < 25.0f && fabsf(bz) < 25.0f) {
      gxBias = bx; gyBias = by; gzBias = bz;
    }
  }
}

int detectFace(float ax, float ay, float az, float gx, float gy, float gz) {
  float spin = fabsf(gx - gxBias) + fabsf(gy - gyBias) + fabsf(gz - gzBias);
  if (spin > MAX_GYRO_DPS) return -1;

  float mag = sqrtf(ax * ax + ay * ay + az * az);
  if (mag < 0.85f || mag > 1.15f) return -1;

  for (int i = 0; i < 3; i++) {
    float dot = ax * REF[i][0] + ay * REF[i][1] + az * REF[i][2];
    if (dot > ENTER_DOT) return i;
  }
  return -1;
}

// ===================== 5. UI HELPERS =====================
void printCentered(const String &txt, int y, uint8_t textSize = 1, uint16_t color = WHITE) {
  int charW = 6 * textSize;
  int w = txt.length() * charW - textSize;
  int x = (oled.width() - w) / 2;
  if (x < 0) x = 0;
  oled.setTextSize(textSize);
  oled.setTextColor(color);
  oled.setCursor(x, y);
  oled.print(txt);
}

int printWrapped(const String &txt, int y, int maxCols, int maxLines, int lineH = 10) {
  int pos = 0, line = 0;
  int len = txt.length();
  oled.setTextSize(1);
  oled.setTextColor(WHITE);

  while (line < maxLines && pos < len) {
    while (pos < len && txt[pos] == ' ') pos++;
    if (pos >= len) break;

    int remaining = len - pos;
    int take = min(remaining, maxCols);
    if (remaining > maxCols) {
      int sp = txt.lastIndexOf(' ', pos + maxCols);
      if (sp > pos) take = sp - pos;
    }

    String seg = txt.substring(pos, pos + take);
    seg.trim();
    printCentered(seg, y + line * lineH, 1, WHITE);
    pos += take;
    line++;
  }
  return line;
}

void drawHeaderBarH(const char *leftTxt, const char *rightTxt = "") {
  oled.fillRect(0, 0, 128, 11, WHITE);
  oled.setTextColor(BLACK);
  oled.setTextSize(1);
  oled.setCursor(3, 2);
  oled.print(leftTxt);
  if (rightTxt[0] != '\0') {
    int rw = strlen(rightTxt) * 6;
    oled.setCursor(125 - rw, 2);
    oled.print(rightTxt);
  }
  oled.setTextColor(WHITE);
}

void drawRightStat(int y, const String &val, const uint8_t *icon, bool deg = false) {
  int extra = deg ? 5 : 0;
  int w = val.length() * 6 + extra;
  int x = 115 - w;
  oled.setTextSize(1);
  oled.setCursor(x, y);
  oled.print(val);
  if (deg) oled.drawCircle(x + val.length() * 6 + 2, y + 1, 1, WHITE);
  oled.drawBitmap(119, y, icon, 8, 8, WHITE);
}

void drawWeatherGraphic(const String &desc) {
  String d = desc;
  d.toUpperCase();

  bool isRain  = d.indexOf("RAIN") >= 0 || d.indexOf("DRIZZLE") >= 0 || d.indexOf("STORM") >= 0;
  bool isSun   = d.indexOf("SUN") >= 0 || d.indexOf("CLEAR") >= 0;
  bool isCloud = d.indexOf("CLOUD") >= 0 || d.indexOf("OVERCAST") >= 0 || d.indexOf("MIST") >= 0;

  if (isSun && !isCloud && !isRain) {
    int cx = 26, cy = 38;
    oled.fillCircle(cx, cy, 5, WHITE);
    for (int a = 0; a < 8; a++) {
      float rad = a * 0.7854f;
      oled.drawLine(cx + cosf(rad) * 7, cy + sinf(rad) * 7,
                    cx + cosf(rad) * 10, cy + sinf(rad) * 10, WHITE);
    }
    return;
  }

  if (!isRain) {
    int sx = 33, sy = 36;
    oled.drawCircle(sx, sy, 4, WHITE);
    oled.drawLine(sx, sy - 6, sx, sy - 8, WHITE);
    oled.drawLine(sx + 5, sy - 5, sx + 7, sy - 7, WHITE);
    oled.drawLine(sx + 6, sy, sx + 8, sy, WHITE);
    oled.drawLine(sx - 5, sy - 5, sx - 7, sy - 7, WHITE);
    oled.fillCircle(24, 41, 8, BLACK);
    oled.fillCircle(31, 43, 7, BLACK);
  }

  int cy = isRain ? 39 : 42;
  oled.fillCircle(17, cy + 2, 5, WHITE);
  oled.fillCircle(24, cy - 1, 6, WHITE);
  oled.fillCircle(31, cy + 1, 5, WHITE);
  oled.fillRect(17, cy + 1, 14, 6, WHITE);

  if (isRain) {
    oled.drawLine(17, 48, 15, 51, WHITE);
    oled.drawLine(24, 48, 22, 51, WHITE);
    oled.drawLine(31, 48, 29, 51, WHITE);
  }
}

// ===================== 6. MODE 0: HORIZONTAL IDLE (128x64) =====================
void drawClock() {
  char timeBuf[6] = "--:--";
  const char *ampm = "AM";

  if (clockBaseMin >= 0) {
    unsigned long elapsedMin = (millis() - clockSyncMs) / 60000UL;
    int total = (clockBaseMin + (int)elapsedMin) % 1440;
    int h24 = total / 60;
    int m   = total % 60;

    ampm = (h24 >= 12) ? "PM" : "AM";
    int h12 = h24 % 12;
    if (h12 == 0) h12 = 12;

    char sep = ((millis() / 1000) % 2 == 0) ? ':' : ' ';
    snprintf(timeBuf, sizeof(timeBuf), "%d%c%02d", h12, sep, m);
  }

  int timeW  = strlen(timeBuf) * 18;
  int badgeW = 20;
  int startX = (128 - (timeW + 6 + badgeW)) / 2;

  oled.setTextSize(3);
  oled.setCursor(startX, 20);
  oled.print(timeBuf);

  int bx = startX + timeW + 5;
  int by = 29;
  oled.fillRoundRect(bx, by, badgeW, 13, 3, WHITE);
  oled.setTextColor(BLACK);
  oled.setTextSize(1);
  oled.setCursor(bx + 4, by + 3);
  oled.print(ampm);
  oled.setTextColor(WHITE);
}

void drawEye() {
  unsigned long now = millis();
  if (now > nextLook) {
    tx = random(-10, 11);
    ty = random(-6, 7);
    nextLook = now + random(1000, 3000);
  }
  px += (tx - px) * 0.25f;
  py += (ty - py) * 0.25f;

  if (now > nextBlink) {
    blinkEnd = now + 120;
    nextBlink = now + random(2500, 5000);
  }
  int h = (now < blinkEnd) ? 4 : 36;
  int r = (h < 16) ? h / 2 : 8;
  int y = 32 + (int)py - h / 2;
  oled.fillRoundRect(26 + (int)px, y, 30, h, r, WHITE);
  oled.fillRoundRect(72 + (int)px, y, 30, h, r, WHITE);
}

void drawTodo() {
  drawHeaderBarH("TO DO", "TASKS");
  if (todo.length() == 0) {
    printCentered("No tasks yet :)", 30, 1, WHITE);
    return;
  }
  int start = 0, line = 0;
  oled.setTextSize(1);
  while (line < 4 && start <= (int)todo.length()) {
    int bar = todo.indexOf('|', start);
    if (bar < 0) bar = todo.length();
    String item = todo.substring(start, bar);
    item.trim();
    if (item.length() > 0) {
      int y = 15 + line * 12;
      oled.drawRect(2, y + 1, 6, 6, WHITE);
      oled.setCursor(12, y);
      oled.print(item.substring(0, 19));
      line++;
    }
    start = bar + 1;
  }
}

void drawWeather() {
  if (!wData.valid) {
    drawHeaderBarH("WEATHER");
    printCentered("Syncing Cairo...", 30, 1, WHITE);
    return;
  }

  oled.setTextSize(3);
  oled.setCursor(2, 3);
  oled.print(wData.temp);
  int degX = 2 + wData.temp.length() * 18 + 5;
  oled.drawCircle(degX, 8, 3, WHITE);
  oled.drawCircle(degX, 8, 4, WHITE);

  drawWeatherGraphic(wData.desc);
  String shortDesc = wData.desc.substring(0, 9);
  shortDesc.toUpperCase();
  int dw = shortDesc.length() * 6;
  oled.setTextSize(1);
  oled.setCursor(max(0, 26 - dw / 2), 54);
  oled.print(shortDesc);

  drawRightStat(2,  wData.feels, ICO_FEELS, true);
  drawRightStat(12, wData.humid, ICO_HUMID);
  drawRightStat(22, wData.wind,  ICO_WIND);
  drawRightStat(32, wData.rain,  ICO_RAIN);
  drawRightStat(42, wData.press, ICO_PRESS);
  drawRightStat(52, wData.vis,   ICO_VIS);
}

// ===================== 7. MODE 1: VERTICAL STUDY (64x128) =====================
void drawStudyVertical() {
  oled.fillRect(0, 0, 64, 13, WHITE);
  printCentered("STUDY", 3, 1, BLACK);

  oled.drawRoundRect(8, 18, 48, 13, 3, WHITE);
  printCentered(state.length() ? state : "IDLE", 21, 1, WHITE);

  oled.drawRoundRect(0, 38, 64, 30, 4, WHITE);
  printCentered(timeStr, 46, 2, WHITE);

  oled.drawFastHLine(4, 75, 56, WHITE);
  printCentered("BLOCKED", 81, 1, WHITE);
  printCentered(blocked, 93, 2, WHITE);

  if (mood.length() > 0) {
    oled.drawFastHLine(4, 113, 56, WHITE);
    printCentered(mood.substring(0, 10), 118, 1, WHITE);
  }
}

// ===================== 8. MODE 2: VERTICAL CHILL (64x128) =====================
void drawChillVertical() {
  oled.fillRect(0, 0, 64, 13, WHITE);
  oled.drawBitmap(5, 2, ICO_NOTE, 8, 8, BLACK);
  oled.setTextColor(BLACK);
  oled.setTextSize(1);
  oled.setCursor(18, 3);
  oled.print("CHILL");
  oled.setTextColor(WHITE);

  int phase = (millis() / 180) % 4;
  const int bars[4][6] = {
    {4, 10, 6, 13, 8, 5},
    {9,  5, 13, 7, 11, 8},
    {6, 13, 8,  4, 6, 12},
    {12, 7, 5, 11, 13, 6}
  };
  for (int i = 0; i < 6; i++) {
    int h = songPlaying ? bars[phase][i] : 2;
    oled.fillRect(9 + i * 8, 33 - h, 5, h, WHITE);
  }
  oled.drawFastHLine(2, 38, 60, WHITE);

  int dash = song.indexOf(" - ");
  if (dash > 0) {
    String title  = song.substring(0, dash);
    String artist = song.substring(dash + 3);
    printWrapped(title, 46, 10, 3, 11);
    printCentered(artist.substring(0, 10), 85, 1, WHITE);
  } else {
    printWrapped(song, 54, 10, 4, 11);
  }

  oled.drawRoundRect(2, 106, 60, 6, 2, WHITE);
  if (songDurationSec > 0) {
    int clamped = constrain(songElapsedSec, 0, songDurationSec);
    int fillW   = (int)((56L * clamped) / songDurationSec);
    if (fillW > 0) oled.fillRect(4, 108, fillW, 2, WHITE);
  }

  char remBuf[12];
  if (songDurationSec > 0) {
    int rem = max(0, songDurationSec - songElapsedSec);
    if (songPlaying) {
      snprintf(remBuf, sizeof(remBuf), "%02d:%02d left", rem / 60, rem % 60);
    } else {
      snprintf(remBuf, sizeof(remBuf), "|| %02d:%02d", rem / 60, rem % 60);
    }
  } else {
    snprintf(remBuf, sizeof(remBuf), songPlaying ? "--:-- left" : "PAUSED");
  }
  printCentered(remBuf, 119, 1, WHITE);
}

// ===================== 9. MASTER DRAW ROUTER =====================
void draw() {
  if      (curMode == 0) oled.setRotation(ROT_IDLE);
  else if (curMode == 1) oled.setRotation(ROT_STUDY);
  else                   oled.setRotation(ROT_CHILL);

  oled.clearDisplay();
  oled.setTextColor(WHITE);

  if (curMode == 0) {
    switch (theme) {
      case T_CLOCK:   drawClock();   break;
      case T_EYE:     drawEye();     break;
      case T_TODO:    drawTodo();    break;
      case T_WEATHER: drawWeather(); break;
    }
  } else if (curMode == 1) {
    drawStudyVertical();
  } else {
    drawChillVertical();
  }
  oled.display();
}

// ===================== 10. NON-BLOCKING SERIAL PARSER =====================
void parseWeather(const String &payload) {
  String parts[8];
  int count = 0, start = 0;
  while (count < 8 && start <= (int)payload.length()) {
    int bar = payload.indexOf('|', start);
    if (bar < 0) bar = payload.length();
    parts[count++] = payload.substring(start, bar);
    start = bar + 1;
  }
  if (count >= 8) {
    wData.temp  = parts[0]; wData.feels = parts[1];
    wData.humid = parts[2]; wData.wind  = parts[3];
    wData.rain  = parts[4]; wData.press = parts[5];
    wData.vis   = parts[6]; wData.desc  = parts[7];
    wData.valid = true;
  } else if (count >= 2 && parts[0].length() > 0) {
    wData.temp  = parts[0];
    wData.desc  = parts[1];
    wData.valid = true;
  }
}

void parseSongPos(const String &payload) {
  int b1 = payload.indexOf('|');
  int b2 = payload.indexOf('|', b1 + 1);
  if (b1 < 0 || b2 < 0) return;
  songElapsedSec  = payload.substring(0, b1).toInt();
  songDurationSec = payload.substring(b1 + 1, b2).toInt();
  songPlaying     = (payload.substring(b2 + 1) == "Playing");
}

void handleCommand(const String &s) {
  if (s == "SYNC") {
    Serial.print("MODE:");
    Serial.println(curMode);
    return;
  }

  if      (s.startsWith("TIME:"))    timeStr = s.substring(5);
  else if (s.startsWith("STATE:"))   state   = s.substring(6);
  else if (s.startsWith("BLOCKED:")) blocked = s.substring(8);
  else if (s.startsWith("MOOD:"))    mood    = s.substring(5);
  else if (s.startsWith("SONG:"))    song    = s.length() > 5 ? s.substring(5) : "Paused";
  else if (s.startsWith("SONGPOS:")) parseSongPos(s.substring(8));
  else if (s.startsWith("TODO:"))    todo    = s.substring(5);
  else if (s.startsWith("WEATHER:")) parseWeather(s.substring(8));
  else if (s.startsWith("CLOCK:")) {
    clockBaseMin = s.substring(6, 8).toInt() * 60 + s.substring(9, 11).toInt();
    clockSyncMs  = millis();
  }
  else if (s.startsWith("THEME:")) {
    String t = s.substring(6);
    Theme newTheme = theme;
    if      (t == "clock")   newTheme = T_CLOCK;
    else if (t == "eye")     newTheme = T_EYE;
    else if (t == "todo")    newTheme = T_TODO;
    else if (t == "weather") newTheme = T_WEATHER;
    if (newTheme != theme) {
      theme = newTheme;
      prefs.putInt("theme", (int)theme);  // Save only when changed
    }
  }
  else return;
  dirty = true;
}

void pollSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (rxLen > 0) {
        rxBuf[rxLen] = '\0';
        String line(rxBuf);
        line.trim();
        handleCommand(line);
        rxLen = 0;
      }
    } else if (rxLen < sizeof(rxBuf) - 1) {
      rxBuf[rxLen++] = c;
    }
  }
}

// ===================== 11. SETUP & LOOP =====================
void setup() {
  Serial.begin(115200);
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(400000);  // Fast 400kHz I2C for smooth eye animation

  prefs.begin("cube", false);
  int saved = prefs.getInt("theme", (int)T_EYE);
  if (saved >= T_CLOCK && saved <= T_WEATHER) theme = (Theme)saved;

  if (!oled.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println("OLED begin FAILED");
  }

  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x6B);
  Wire.write(0x00);
  Wire.endTransmission();

  calibrateGyroBias();
  draw();
}

void loop() {
  unsigned long now = millis();

  // 1. Poll MPU6050 at 50 Hz
  if (now - lastSensor >= 20) {
    lastSensor = now;
    float ax, ay, az, gx, gy, gz;
    if (readImuRaw(ax, ay, az, gx, gy, gz)) {
      int f = detectFace(ax, ay, az, gx, gy, gz);
      if (f == -1) {
        candidate = -1;
      } else if (f != candidate) {
        candidate = f;
        since = now;
      } else if (candidate != sentFace && now - since >= STABLE_MS) {
        sentFace = candidate;
        curMode  = sentFace;
        Serial.print("MODE:");
        Serial.println(sentFace);
        dirty = true;
      }
    }
  }

  // 2. Non-blocking serial commands
  pollSerial();

  // 3. Animation refresh timers
  unsigned long gap = 0;
  if (curMode == 0) {
    if (theme == T_EYE)   gap = 40;
    if (theme == T_CLOCK) gap = 1000;
  } else if (curMode == 2 && songPlaying) {
    gap = 180;
  }
  if (gap && now - lastAnim >= gap) {
    lastAnim = now;
    dirty = true;
  }

  if (dirty) {
    draw();
    dirty = false;
  }
}