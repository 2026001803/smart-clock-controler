#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <EEPROM.h>
#include <time.h>
#include <Ticker.h>
#include "dashboard_page.h"

// Wi-Fi and weather settings. Do not publish these credentials.
const char* WIFI_SSID = "..";
const char* WIFI_PASSWORD = "00000000";
const char* OWM_API_KEY = "796ea15c4d7ccffaa84bce21bb37d06f";
const char* DEFAULT_CITY = "월계동 (노원구)";
const char* WOLGYE_LAT = "37.6298479";
const char* WOLGYE_LON = "127.0541062";

// ==========================================
// 2. 핀 번호 및 LCD 주소 설정 (NodeMCU ESP8266 기준)
// ==========================================
const uint8_t LCD_ADDR = 0x27;  // I2C LCD 주소 (안 나오면 0x3F로 변경)

#define DHTPIN  D4              // GPIO2: DHT11 데이터 핀
#define DHTTYPE DHT11

const int BUZZER_PIN  = D8;     // GPIO15: 부저 (+)

// ==========================================
// 3. 동작 주기
// ==========================================
const unsigned long REFRESH_INTERVAL_MS = 500;     // LCD 갱신 주기 (0.5초)
const unsigned long SENSOR_INTERVAL_MS  = 2000;    // DHT11 측정 주기 (2초)
const unsigned long ALARM_DURATION_MS    = 30000;   // 알람 자동 종료 시간 (30초)
const unsigned long WEATHER_REFRESH_INTERVAL_MS = 10UL * 60UL * 1000UL;
const unsigned long WEATHER_RETRY_INTERVAL_MS = 60UL * 1000UL;
const unsigned long TOP_ROW_SLOT_MS = 5000UL;
const unsigned long WIFI_RETRY_INTERVAL_MS = 15000UL;

// ==========================================
// 4. EEPROM 영구 저장 구조체 (일정/할일/설정)
// ==========================================
const uint32_t EEPROM_MAGIC = 0x434C4B33;
const uint32_t ALARM_CONFIG_MAGIC = 0x414C4D31;
const uint32_t WEB_CONFIG_MAGIC = 0x57454231;
const int MAX_SCHEDULES = 5;
const int MAX_TODOS     = 6;

struct ScheduleItem {
  bool used;
  char title[32];
  int16_t year;
  int8_t month;
  int8_t day;
};

struct TodoItem {
  bool used;
  bool done;
  char text[40];
};

struct PersistData {
  uint32_t magic;
  uint8_t themeMode;   // 0: 자동(낮/밤 시간대), 1: 항상 밝게(낮), 2: 항상 어둡게(밤)
  uint8_t hourFormat;  // 1: 24-hour, 2: 12-hour
  uint8_t dayStartHour;
  uint8_t nightStartHour;
  bool chimeEnabled;   // 정각 알림음 ON/OFF (야간엔 자동 무음)
  char city[24];
  ScheduleItem schedules[MAX_SCHEDULES];
  TodoItem todos[MAX_TODOS];
  uint32_t alarmConfigMagic;
  bool alarmEnabled;
  uint8_t alarmHour;
  uint8_t alarmMinute;
  uint8_t alarmPattern;
};

struct WebConfigData {
  uint32_t magic;
  uint16_t autoCycleMs;
  bool envWarningsEnabled;
  bool scheduleDone[MAX_SCHEDULES];
  bool scheduleLcdVisible[MAX_SCHEDULES];
  bool todoLcdVisible[MAX_TODOS];
};

// ==========================================
// 5. 전역 객체 및 상태 변수
// ==========================================
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);
DHT dht(DHTPIN, DHTTYPE);
ESP8266WebServer server(80);

PersistData cfg;
WebConfigData webCfg;

unsigned long lastRefreshMs = 0;
unsigned long lastSensorMs  = 0;
unsigned long lastWeatherUpdateMs = 0;
unsigned long lastAirUpdateMs = 0;
unsigned long lastWifiRetryMs = 0;
bool wifiWasConnected = false;

float indoorTemp = NAN;
float indoorHum  = NAN;

String outdoorWeather = "";
String outdoorTemp    = "";
String cityLat        = "37.6298479";
String cityLon        = "127.0541062";
bool   weatherReady   = false;
int    lastWeatherHttpCode = 0;
int    lastAirHttpCode = 0;

float pm25Value = -1.0;
float pm10Value = -1.0;
int   aqiLevel  = 0;      // 1(Good) ~ 5(Very Poor)
bool  dustReady = false;

bool isNightNow       = false;
int  lastChimeHour    = -1;
bool alarmActive = false;
unsigned long alarmStartedMs = 0;
unsigned long alarmSegmentStartedMs = 0;
uint8_t alarmSegmentIndex = 0;
int lastAlarmDateKey = -1;
Ticker alarmTicker;
// ==========================================
// 6. 웹 API 서버
// ==========================================

// ==========================================
// 7. 보조 함수 (EEPROM, JSON 파싱, LCD 출력, D-Day 계산)
// ==========================================
void beep(int frequency, int durationMs) {
  tone(BUZZER_PIN, frequency, durationMs);
}

// ASCII 범위 외 문자(한글 등)는 16x2 LCD 깨짐 방지를 위해 치환
String toLcdAscii(const String& s) {
  String out = "";
  for (size_t i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c >= 32 && c <= 126) out += (char)c;
  }
  return out;
}

void printLcdLine(int row, const String& text) {
  String clean = toLcdAscii(text);
  char buf[17] = "                ";
  size_t textLen = clean.length();
  if (textLen > 16) textLen = 16;
  size_t start = (16 - textLen) / 2;
  memcpy(buf + start, clean.c_str(), textLen);
  buf[16] = '\0';
  lcd.setCursor(0, row);
  lcd.print(buf);
}

String jsonEscape(const char* s) {
  String out = "";
  while (*s) {
    char c = *s++;
    if (c == '"' || c == '\\') out += '\\';
    if ((unsigned char)c >= 32) out += c;
  }
  return out;
}

void saveConfig() {
  EEPROM.put(0, cfg);
  EEPROM.put(sizeof(PersistData), webCfg);
  EEPROM.commit();
}

void resetWebConfig() {
  memset(&webCfg, 0, sizeof(webCfg));
  webCfg.magic = WEB_CONFIG_MAGIC;
  webCfg.autoCycleMs = 3500;
  memset(webCfg.scheduleLcdVisible, 1, sizeof(webCfg.scheduleLcdVisible));
  memset(webCfg.todoLcdVisible, 1, sizeof(webCfg.todoLcdVisible));
}

void loadConfig() {
  EEPROM.begin(sizeof(PersistData) + sizeof(WebConfigData));
  EEPROM.get(sizeof(PersistData), webCfg);
  bool webConfigReset = webCfg.magic != WEB_CONFIG_MAGIC ||
                        webCfg.autoCycleMs < 1000 ||
                        webCfg.autoCycleMs > 60000;
  if (webConfigReset) resetWebConfig();

  EEPROM.get(0, cfg);
  if (cfg.magic != EEPROM_MAGIC) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic          = EEPROM_MAGIC;
    cfg.themeMode      = 0;   // 자동 낮/밤 전환
    cfg.hourFormat     = 1;   // 24-hour time
    cfg.dayStartHour   = 7;   // 오전 7시 밝아짐
    cfg.nightStartHour = 22;  // 밤 10시 어두워짐
    cfg.chimeEnabled   = true;
    strncpy(cfg.city, DEFAULT_CITY, sizeof(cfg.city) - 1);
    cfg.alarmConfigMagic = ALARM_CONFIG_MAGIC;
    cfg.alarmEnabled   = false;
    cfg.alarmHour      = 7;
    cfg.alarmMinute    = 0;
    cfg.alarmPattern   = 0;
    saveConfig();
  } else if (cfg.alarmConfigMagic != ALARM_CONFIG_MAGIC ||
             cfg.alarmHour > 23 || cfg.alarmMinute > 59 || cfg.alarmPattern > 2) {
    cfg.alarmConfigMagic = ALARM_CONFIG_MAGIC;
    cfg.alarmEnabled   = false;
    cfg.alarmHour      = 7;
    cfg.alarmMinute    = 0;
    cfg.alarmPattern   = 0;
    saveConfig();
  } else if (webConfigReset) {
    saveConfig();
  }
  if (cfg.hourFormat != 1 && cfg.hourFormat != 2) {
    cfg.hourFormat = 1;
    saveConfig();
  }
  if (strcmp(cfg.city, "Seoul,KR") == 0) {
    strncpy(cfg.city, DEFAULT_CITY, sizeof(cfg.city) - 1);
    cfg.city[sizeof(cfg.city) - 1] = '\0';
    saveConfig();
  }
}

String extractJsonString(const String& json, const String& key) {
  String pattern = "\"" + key + "\":\"";
  int start = json.indexOf(pattern);
  if (start < 0) return "";
  start += pattern.length();
  int end = json.indexOf("\"", start);
  if (end < 0) return "";
  return json.substring(start, end);
}

String extractJsonNumber(const String& json, const String& key) {
  String pattern = "\"" + key + "\":";
  int start = json.indexOf(pattern);
  if (start < 0) return "";
  start += pattern.length();
  int end = start;
  while (end < (int)json.length()) {
    char c = json.charAt(end);
    if (c == ',' || c == '}' || c == ' ') break;
    end++;
  }
  return json.substring(start, end);
}

String aqiToShortText(int aqi) {
  switch (aqi) {
    case 1: return "Good";
    case 2: return "Fair";
    case 3: return "Mid";
    case 4: return "Poor";
    case 5: return "Bad";
    default: return "--";
  }
}

String aqiToKorText(int aqi) {
  switch (aqi) {
    case 1: return "매우 좋음";
    case 2: return "좋음";
    case 3: return "보통";
    case 4: return "나쁨";
    case 5: return "매우 나쁨";
    default: return "정보 없음";
  }
}

// ==========================================
// 8. 센서 및 인터넷 API (날씨 + 미세먼지)
// ==========================================
void updateAirPollution() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (String(OWM_API_KEY) == "YOUR_API_KEY" || String(OWM_API_KEY).length() < 10) return;

  WiFiClient client;
  HTTPClient http;
  String url = "http://api.openweathermap.org/data/2.5/air_pollution?lat=" +
               cityLat + "&lon=" + cityLon + "&appid=" + String(OWM_API_KEY);

  if (http.begin(client, url)) {
    http.setTimeout(3000);
    int httpCode = http.GET();
    lastAirHttpCode = httpCode;
    if (httpCode == HTTP_CODE_OK) {
      String payload = http.getString();
      String aqiStr  = extractJsonNumber(payload, "aqi");
      String pm25Str = extractJsonNumber(payload, "pm2_5");
      String pm10Str = extractJsonNumber(payload, "pm10");

      if (pm25Str.length() > 0) {
        aqiLevel  = aqiStr.toInt();
        pm25Value = pm25Str.toFloat();
        pm10Value = pm10Str.toFloat();
        dustReady = true;
      }
    } else {
      Serial.printf("Air pollution HTTP error: %d (%s)\n", httpCode,
                    httpCode < 0 ? HTTPClient::errorToString(httpCode).c_str() : "server response");
    }
    http.end();
  } else {
    lastAirHttpCode = -1000;
    Serial.println("Air pollution request failed: HTTP begin");
  }
}

void updateOutdoorWeather() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (String(OWM_API_KEY) == "YOUR_API_KEY" || String(OWM_API_KEY).length() < 10) {
    weatherReady = false;
    return;
  }

  WiFiClient client;
  HTTPClient http;
  String url = "http://api.openweathermap.org/data/2.5/weather?";
  if (String(cfg.city) == String(DEFAULT_CITY)) {
    cityLat = WOLGYE_LAT;
    cityLon = WOLGYE_LON;
    url += "lat=" + cityLat + "&lon=" + cityLon;
  } else {
    url += "q=" + String(cfg.city);
  }
  url += "&appid=" + String(OWM_API_KEY) + "&units=metric";

  if (http.begin(client, url)) {
    http.setTimeout(3000);
    int httpCode = http.GET();
    lastWeatherHttpCode = httpCode;
    if (httpCode == HTTP_CODE_OK) {
      String payload     = http.getString();
      String mainWeather = extractJsonString(payload, "main");
      String tempStr     = extractJsonNumber(payload, "temp");
      String latStr      = extractJsonNumber(payload, "lat");
      String lonStr      = extractJsonNumber(payload, "lon");

      if (mainWeather.length() > 0 && tempStr.length() > 0) {
        outdoorWeather = mainWeather;
        outdoorTemp    = String(tempStr.toFloat(), 1);
        weatherReady   = true;
      }
      if (latStr.length() > 0 && lonStr.length() > 0) {
        cityLat = latStr;
        cityLon = lonStr;
      }
    } else {
      Serial.printf("Weather HTTP error: %d (%s)\n", httpCode,
                    httpCode < 0 ? HTTPClient::errorToString(httpCode).c_str() : "server response");
    }
    http.end();
  } else {
    lastWeatherHttpCode = -1000;
    Serial.println("Weather request failed: HTTP begin");
  }
}

void updateIndoorSensor() {
  float h = dht.readHumidity();
  float t = dht.readTemperature();
  if (!isnan(h) && !isnan(t)) {
    indoorHum  = h;
    indoorTemp = t;
  }
}

// ==========================================
// 9. 일정 D-Day 계산 및 낮/밤 테마 판단
// ==========================================
long calcDaysDiff(int targetY, int targetM, int targetD) {
  time_t now = time(nullptr);
  struct tm* cur = localtime(&now);
  if (cur->tm_year + 1900 < 2020) return 9999;

  struct tm tmToday = *cur;
  tmToday.tm_hour = 12; tmToday.tm_min = 0; tmToday.tm_sec = 0; tmToday.tm_isdst = -1;

  struct tm tmTarget = {};
  tmTarget.tm_year  = targetY - 1900;
  tmTarget.tm_mon   = targetM - 1;
  tmTarget.tm_mday  = targetD;
  tmTarget.tm_hour  = 12; tmTarget.tm_min = 0; tmTarget.tm_sec = 0; tmTarget.tm_isdst = -1;

  time_t tToday  = mktime(&tmToday);
  time_t tTarget = mktime(&tmTarget);
  return (long)round(difftime(tTarget, tToday) / 86400.0);
}

String formatDday(long diff) {
  if (diff == 9999) return "D-?";
  if (diff == 0)    return "D-Day";
  if (diff > 0)     return "D-" + String(diff);
  return "D+" + String(-diff);
}

// LCD 표시가 켜진 일정 중 가장 가까운 미래 일정 찾기
int findNearestSchedule(long& outDiff) {
  int bestIdx = -1;
  long bestDiff = 999999;
  for (int i = 0; i < MAX_SCHEDULES; i++) {
    if (!cfg.schedules[i].used || !webCfg.scheduleLcdVisible[i]) continue;
    long d = calcDaysDiff(cfg.schedules[i].year, cfg.schedules[i].month, cfg.schedules[i].day);
    if (d < 0) continue;
    if (bestIdx < 0 || d < bestDiff) {
      bestIdx = i; bestDiff = d;
    }
  }
  outDiff = bestDiff;
  return bestIdx;
}

void updateThemeAndChime() {
  time_t now = time(nullptr);
  struct tm* t = localtime(&now);
  bool synced = (t->tm_year + 1900 >= 2020);

  bool wantNight = false;
  if (cfg.themeMode == 1) {
    wantNight = false;
  } else if (cfg.themeMode == 2) {
    wantNight = true;
  } else if (synced) {
    int h = t->tm_hour;
    if (cfg.dayStartHour < cfg.nightStartHour) {
      wantNight = (h < cfg.dayStartHour || h >= cfg.nightStartHour);
    } else {
      wantNight = (h >= cfg.nightStartHour && h < cfg.dayStartHour);
    }
  }

  if (wantNight != isNightNow) {
    isNightNow = wantNight;
    if (isNightNow) lcd.noBacklight();
    else            lcd.backlight();
  }

  // 정각 시보 (야간 모드일 땐 자동 무음)
  if (synced && cfg.chimeEnabled && !isNightNow && !alarmActive &&
      t->tm_min == 0 && t->tm_sec <= 2) {
    if (lastChimeHour != t->tm_hour) {
      lastChimeHour = t->tm_hour;
      beep(2000, 120);
    }
  }
}

uint8_t alarmSegmentCount(uint8_t pattern) {
  return pattern == 0 ? 4 : 6;
}

uint16_t alarmSegmentDuration(uint8_t pattern, uint8_t segment) {
  if (pattern == 0) {
    const uint16_t durations[] = {150, 150, 150, 450};
    return durations[segment];
  }
  if (pattern == 1) {
    const uint16_t durations[] = {600, 150, 180, 150, 180, 450};
    return durations[segment];
  }
  const uint16_t durations[] = {120, 100, 240, 100, 360, 450};
  return durations[segment];
}

void setAlarmSegmentOutput() {
  digitalWrite(BUZZER_PIN, alarmSegmentIndex % 2 == 0 ? HIGH : LOW);
}

void stopAlarm() {
  alarmActive = false;
  noTone(BUZZER_PIN);
  digitalWrite(BUZZER_PIN, LOW);
}

void startAlarm() {
  noTone(BUZZER_PIN);
  alarmActive = true;
  alarmStartedMs = millis();
  alarmSegmentStartedMs = alarmStartedMs;
  alarmSegmentIndex = 0;
  setAlarmSegmentOutput();
}

  void tickAlarm() {
  if (!alarmActive) return;
  unsigned long nowMs = millis();
  if (nowMs - alarmStartedMs >= ALARM_DURATION_MS) {
    stopAlarm();
    return;
  }

  if (nowMs - alarmSegmentStartedMs >=
      alarmSegmentDuration(cfg.alarmPattern, alarmSegmentIndex)) {
    alarmSegmentStartedMs = nowMs;
    alarmSegmentIndex++;
    if (alarmSegmentIndex >= alarmSegmentCount(cfg.alarmPattern)) {
      alarmSegmentIndex = 0;
    }
    setAlarmSegmentOutput();
  }
}
  void updateAlarm() {
  time_t now = time(nullptr);
  struct tm* t = localtime(&now);
  bool synced = (t->tm_year + 1900 >= 2020);

  if (alarmActive && !cfg.alarmEnabled) stopAlarm();

  if (cfg.alarmEnabled && synced && t->tm_hour == cfg.alarmHour &&
      t->tm_min == cfg.alarmMinute) {
    int dateKey = (t->tm_year + 1900) * 1000 + t->tm_yday;
    if (dateKey != lastAlarmDateKey) {
      lastAlarmDateKey = dateKey;
      startAlarm();
    }
  }

  
}

// ==========================================
// 10. LCD 화면 출력 (기본 시계 / 환경+미세먼지 / 일정+할일)
// ==========================================
uint8_t weatherIcon(const String& w) {
  if (w == "Clear") return 0;
  if (w == "Rain" || w == "Drizzle") return 1;
  if (w == "Clouds") return 2;
  if (w == "Snow") return 3;
  if (w == "Thunderstorm") return 4;
  if (w == "Mist" || w == "Fog" || w == "Haze" || w == "Smoke") return 5;
  return 255;
}

void initWeatherIcons() {
  byte sun[8] = {
    B00100, B10101, B01110, B11111,
    B01110, B10101, B00100, B00000
  };
  byte drops[8] = {
    B00100, B00100, B01110, B01110,
    B11111, B01110, B00100, B00000
  };
  byte cloud[8] = {
    B00000, B00110, B01111, B11111,
    B11111, B01110, B00000, B00000
  };
  byte snow[8] = {
    B00100, B10101, B01110, B11111,
    B01110, B10101, B00100, B00000
  };
  byte storm[8] = {
    B00000, B00110, B01111, B11111,
    B00100, B01100, B01000, B00000
  };
  byte fog[8] = {
    B00000, B00000, B11111, B00000,
    B01110, B00000, B11111, B00000
  };
  byte degree[8] = {
    B00110, B01001, B01001, B00110,
    B00000, B00000, B00000, B00000
  };
  lcd.createChar(0, sun);
  lcd.createChar(1, drops);
  lcd.createChar(2, cloud);
  lcd.createChar(3, snow);
  lcd.createChar(4, storm);
  lcd.createChar(5, fog);
  lcd.createChar(6, degree);
}

void printDateWeatherLine(const String& date, uint8_t icon,
                          const String& temperature) {
  size_t weatherLength = temperature.length() + 4;
  size_t maxDateLength = 16 - weatherLength - 1;
  String dateText = date;
  if (dateText.length() > maxDateLength) {
    dateText.remove(0, dateText.length() - maxDateLength);
  }
  lcd.setCursor(0, 0);
  lcd.print("                ");
  lcd.setCursor(0, 0);
  lcd.print(dateText);
  lcd.setCursor(16 - weatherLength, 0);
  if (icon <= 5) lcd.write(icon);
  else lcd.write((uint8_t)'?');
  lcd.print(' ');
  lcd.print(temperature);
  lcd.write((uint8_t)6);
  lcd.print('C');
}

void printIndoorTemperatureLine(const String& temperature) {
  String prefix = "Indoor ";
  size_t contentLength = prefix.length() + temperature.length() + 2;
  size_t start = (16 - contentLength) / 2;

  lcd.setCursor(0, 0);
  lcd.print("                ");
  lcd.setCursor(start, 0);
  lcd.print(prefix);
  lcd.print(temperature);
  lcd.write((uint8_t)6);
  lcd.print('C');
}

void showClockPage() {
  time_t now = time(nullptr);
  struct tm* t = localtime(&now);
  bool timeSynced = t->tm_year + 1900 >= 2020;
  String dateText = "--/--/--";

  if (timeSynced) {
    char date[9];
    snprintf(date, sizeof(date), "%02d/%02d/%02d",
             (t->tm_year + 1900) % 100, t->tm_mon + 1, t->tm_mday);
    dateText = date;
    char timeText[16];
    if (cfg.hourFormat == 2) {
      int hour12 = t->tm_hour % 12;
      if (hour12 == 0) hour12 = 12;
      snprintf(timeText, sizeof(timeText), "%d:%02d:%02d %s",
               hour12, t->tm_min, t->tm_sec, t->tm_hour < 12 ? "AM" : "PM");
    } else {
      snprintf(timeText, sizeof(timeText), "%02d:%02d:%02d",
               t->tm_hour, t->tm_min, t->tm_sec);
    }
    printLcdLine(1, timeText);
  } else {
    printLcdLine(1, "Syncing Time...");
  }

  String temperature = "--";
  uint8_t icon = 255;
  if (weatherReady) {
    temperature = String((int)round(outdoorTemp.toFloat()));
    icon = weatherIcon(outdoorWeather);
  }

  long scheduleDiff = 0;
  int scheduleIdx = timeSynced ? findNearestSchedule(scheduleDiff) : -1;
  int visibleTodoCount = 0;
  for (int i = 0; i < MAX_TODOS; i++) {
    if (cfg.todos[i].used && !cfg.todos[i].done && webCfg.todoLcdVisible[i]) {
      visibleTodoCount++;
    }
  }

  unsigned long topRowSlot = (millis() / TOP_ROW_SLOT_MS) % 4;
  unsigned long itemCycle = millis() / (TOP_ROW_SLOT_MS * 4);
  bool showSchedule = scheduleIdx >= 0 &&
      (topRowSlot == 0 || (visibleTodoCount == 0 && topRowSlot == 1));
  bool showTodo = visibleTodoCount > 0 &&
      (topRowSlot == 1 || (scheduleIdx < 0 && topRowSlot == 0));
  if (showSchedule) {
    String prefix = formatDday(scheduleDiff) + " ";
    String title = toLcdAscii(cfg.schedules[scheduleIdx].title);
    if (title.length() == 0) title = "Event";
    size_t titleLimit = 16 - prefix.length();
    if (title.length() > titleLimit) title.remove(titleLimit);
    printLcdLine(0, prefix + title);
  } else if (showTodo) {
    int selectedTodo = itemCycle % visibleTodoCount;
    for (int i = 0; i < MAX_TODOS; i++) {
      const TodoItem& item = cfg.todos[i];
      if (!item.used || item.done || !webCfg.todoLcdVisible[i]) continue;
      if (selectedTodo-- == 0) {
        String text = toLcdAscii(item.text);
        printLcdLine(0, text.length() > 0 ? text : "Task");
        break;
      }
    }
  } else if (topRowSlot == 3) {
    String ipAddress = WiFi.localIP().toString();
    printLcdLine(0, ipAddress.length() <= 13 ? "IP:" + ipAddress : ipAddress);
  } else {
    printDateWeatherLine(dateText, icon, temperature);
  }
}

void showIndoorPage() {
  if (!isnan(indoorTemp)) {
    printIndoorTemperatureLine(String((int)round(indoorTemp)));
  } else {
    printIndoorTemperatureLine("--");
  }

  char line2[17];
  if (!isnan(indoorHum)) {
    snprintf(line2, sizeof(line2), "RH:%.0f%% Air:%s",
             indoorHum, aqiToShortText(aqiLevel).c_str());
  } else {
    snprintf(line2, sizeof(line2), "RH:--%% Air:%s", aqiToShortText(aqiLevel).c_str());
  }
  printLcdLine(1, line2);
}

void showDustPage() {
  char line1[17];
  char line2[17];
  if (dustReady) {
    snprintf(line1, sizeof(line1), "PM2.5:%.0f ug/m3", pm25Value);
    snprintf(line2, sizeof(line2), "PM10:%.0f ug/m3", pm10Value);
  } else {
    snprintf(line1, sizeof(line1), "PM2.5: -- ug/m3");
    snprintf(line2, sizeof(line2), "PM10: -- ug/m3");
  }
  printLcdLine(0, line1);
  printLcdLine(1, line2);
}

void showSchedulePage() {
  long diff = 0;
  int sIdx = findNearestSchedule(diff);
  if (sIdx >= 0) {
    String dStr = formatDday(diff);
    String title = toLcdAscii(cfg.schedules[sIdx].title);
    if (title.length() == 0) title = "Event";
    printLcdLine(0, dStr + " " + title);
  } else {
    printLcdLine(0, "No Schedule");
  }

  int visibleTodoCount = 0;
  int undoneCount = 0;
  String firstTodo = "";
  for (int i = 0; i < MAX_TODOS; i++) {
    if (cfg.todos[i].used && webCfg.todoLcdVisible[i]) {
      visibleTodoCount++;
    }
    if (cfg.todos[i].used && !cfg.todos[i].done && webCfg.todoLcdVisible[i]) {
      undoneCount++;
      if (firstTodo.length() == 0) firstTodo = toLcdAscii(cfg.todos[i].text);
    }
  }
  if (undoneCount > 0) {
    if (firstTodo.length() == 0) firstTodo = "Task";
    printLcdLine(1, "Tasks(" + String(undoneCount) + "):" + firstTodo);
  } else if (visibleTodoCount == 0) {
    printLcdLine(1, "No LCD Tasks");
  } else {
    printLcdLine(1, "All Tasks Done!");
  }
}

bool hasAnyScheduleOrTodo() {
  for (int i = 0; i < MAX_SCHEDULES; i++) {
    if (cfg.schedules[i].used && webCfg.scheduleLcdVisible[i]) return true;
  }
  for (int i = 0; i < MAX_TODOS; i++) {
    if (cfg.todos[i].used && webCfg.todoLcdVisible[i]) return true;
  }
  return false;
}

// ==========================================
// 11. 웹 서버 라우팅 (노트북 컨트롤)
// ==========================================
String buildStatusJson() {
  time_t now = time(nullptr);
  struct tm* t = localtime(&now);
  bool ntpSynced = t->tm_year + 1900 >= 2020;
  char dateBuf[16] = "Syncing...";
  char timeBuf[16] = "--:--:--";
  if (ntpSynced) {
    snprintf(dateBuf, sizeof(dateBuf), "%04d-%02d-%02d", t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
    snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d:%02d", t->tm_hour, t->tm_min, t->tm_sec);
  }

  String json = "{";
  json += "\"wifiConnected\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false") + ",";
  json += "\"ntpSynced\":" + String(ntpSynced ? "true" : "false") + ",";
  json += "\"epoch\":" + String((uint32_t)now) + ",";
  json += "\"weatherHttp\":" + String(lastWeatherHttpCode) + ",";
  json += "\"airHttp\":" + String(lastAirHttpCode) + ",";
  json += "\"date\":\"" + String(dateBuf) + "\",";
  json += "\"time\":\"" + String(timeBuf) + "\",";
  json += "\"inTemp\":\"" + (isnan(indoorTemp) ? String("--") : String(indoorTemp, 1)) + "\",";
  json += "\"inHum\":\""  + (isnan(indoorHum)  ? String("--") : String(indoorHum, 0))  + "\",";
  json += "\"outWeather\":\"" + (weatherReady ? outdoorWeather : String("N/A")) + "\",";
  json += "\"outTemp\":\""    + (weatherReady ? outdoorTemp : String("--")) + "\",";
  json += "\"pm25\":\"" + (dustReady ? String(pm25Value, 1) : String("--")) + "\",";
  json += "\"pm10\":\"" + (dustReady ? String(pm10Value, 1) : String("--")) + "\",";
  json += "\"aqiText\":\"" + aqiToKorText(aqiLevel) + "\",";
  json += "\"isNight\":" + String(isNightNow ? "true" : "false") + ",";
  json += "\"themeMode\":" + String(cfg.themeMode) + ",";
  json += "\"screenMode\":1,";
  json += "\"hourFormat\":" + String(cfg.hourFormat) + ",";
  json += "\"dayStart\":" + String(cfg.dayStartHour) + ",";
  json += "\"nightStart\":" + String(cfg.nightStartHour) + ",";
  json += "\"chimeEnabled\":" + String(cfg.chimeEnabled ? "true" : "false") + ",";
  json += "\"alarmEnabled\":" + String(cfg.alarmEnabled ? "true" : "false") + ",";
  json += "\"alarmHour\":" + String(cfg.alarmHour) + ",";
  json += "\"alarmMinute\":" + String(cfg.alarmMinute) + ",";
  json += "\"alarmPattern\":" + String(cfg.alarmPattern) + ",";
  json += "\"alarmActive\":" + String(alarmActive ? "true" : "false") + ",";
  json += "\"autoCycleSeconds\":" + String(webCfg.autoCycleMs / 1000.0f, 1) + ",";
  json += "\"envWarningsEnabled\":" + String(webCfg.envWarningsEnabled ? "true" : "false") + ",";
  json += "\"city\":\"" + jsonEscape(cfg.city) + "\",";

  json += "\"schedules\":[";
  bool first = true;
  for (int i = 0; i < MAX_SCHEDULES; i++) {
    if (!cfg.schedules[i].used) continue;
    if (!first) json += ",";
    first = false;
    long diff = calcDaysDiff(cfg.schedules[i].year, cfg.schedules[i].month, cfg.schedules[i].day);
    char dStr[12];
    snprintf(dStr, sizeof(dStr), "%04d-%02d-%02d",
             cfg.schedules[i].year, cfg.schedules[i].month, cfg.schedules[i].day);
    json += "{\"idx\":" + String(i) + ",\"title\":\"" + jsonEscape(cfg.schedules[i].title) +
            "\",\"date\":\"" + String(dStr) + "\",\"dday\":\"" + formatDday(diff) +
            "\",\"done\":" + String(webCfg.scheduleDone[i] ? "true" : "false") +
            ",\"lcdVisible\":" + String(webCfg.scheduleLcdVisible[i] ? "true" : "false") + "}";
  }
  json += "],\"todos\":[";
  first = true;
  for (int i = 0; i < MAX_TODOS; i++) {
    if (!cfg.todos[i].used) continue;
    if (!first) json += ",";
    first = false;
    json += "{\"idx\":" + String(i) + ",\"done\":" + String(cfg.todos[i].done ? "true" : "false") +
            ",\"lcdVisible\":" + String(webCfg.todoLcdVisible[i] ? "true" : "false") +
            ",\"text\":\"" + jsonEscape(cfg.todos[i].text) + "\"}";
  }
  json += "]}";
  return json;
}

void handleStatus() {
  server.send(200, "application/json; charset=utf-8", buildStatusJson());
}

void handleScheduleAdd() {
  String dateStr = server.arg("date");
  String title   = server.arg("title");
  int y = 0, m = 0, d = 0;
  if (sscanf(dateStr.c_str(), "%d-%d-%d", &y, &m, &d) == 3 && title.length() > 0) {
    for (int i = 0; i < MAX_SCHEDULES; i++) {
      if (!cfg.schedules[i].used) {
        cfg.schedules[i].used  = true;
        webCfg.scheduleDone[i] = false;
        webCfg.scheduleLcdVisible[i] = true;
        cfg.schedules[i].year  = y;
        cfg.schedules[i].month = m;
        cfg.schedules[i].day   = d;
        strncpy(cfg.schedules[i].title, title.c_str(), sizeof(cfg.schedules[i].title) - 1);
        cfg.schedules[i].title[sizeof(cfg.schedules[i].title) - 1] = '\0';
        saveConfig();
        break;
      }
    }
  }
  server.send(200, "text/plain", "OK");
}

void handleScheduleDel() {
  int idx = server.arg("idx").toInt();
  if (idx >= 0 && idx < MAX_SCHEDULES && cfg.schedules[idx].used) {
    cfg.schedules[idx].used = false;
    webCfg.scheduleDone[idx] = false;
    webCfg.scheduleLcdVisible[idx] = true;
    saveConfig();
    server.send(200, "text/plain", "OK");
    return;
  }
  server.send(400, "text/plain", "Invalid schedule");
}

void handleScheduleToggle() {
  int idx = server.arg("idx").toInt();
  if (idx < 0 || idx >= MAX_SCHEDULES || !cfg.schedules[idx].used) {
    server.send(400, "text/plain", "Invalid schedule");
    return;
  }
  webCfg.scheduleDone[idx] = !webCfg.scheduleDone[idx];
  saveConfig();
  server.send(200, "text/plain", "OK");
}

void handleScheduleLcd() {
  int idx = server.arg("idx").toInt();
  if (idx < 0 || idx >= MAX_SCHEDULES || !cfg.schedules[idx].used ||
      !server.hasArg("visible")) {
    server.send(400, "text/plain", "Invalid schedule visibility");
    return;
  }
  webCfg.scheduleLcdVisible[idx] = server.arg("visible") == "1";
  saveConfig();
  server.send(200, "text/plain", "OK");
}

void handleTodoAdd() {
  String text = server.arg("text");
  if (text.length() > 0) {
    for (int i = 0; i < MAX_TODOS; i++) {
      if (!cfg.todos[i].used) {
        cfg.todos[i].used = true;
        cfg.todos[i].done = false;
        webCfg.todoLcdVisible[i] = true;
        strncpy(cfg.todos[i].text, text.c_str(), sizeof(cfg.todos[i].text) - 1);
        cfg.todos[i].text[sizeof(cfg.todos[i].text) - 1] = '\0';
        saveConfig();
        break;
      }
    }
  }
  server.send(200, "text/plain", "OK");
}

void handleTodoToggle() {
  int idx = server.arg("idx").toInt();
  if (idx >= 0 && idx < MAX_TODOS && cfg.todos[idx].used) {
    cfg.todos[idx].done = !cfg.todos[idx].done;
    saveConfig();
  }
  server.send(200, "text/plain", "OK");
}

void handleTodoDel() {
  int idx = server.arg("idx").toInt();
  if (idx >= 0 && idx < MAX_TODOS && cfg.todos[idx].used) {
    cfg.todos[idx].used = false;
    webCfg.todoLcdVisible[idx] = true;
    saveConfig();
    server.send(200, "text/plain", "OK");
    return;
  }
  server.send(400, "text/plain", "Invalid todo");
}

void handleTodoLcd() {
  int idx = server.arg("idx").toInt();
  if (idx < 0 || idx >= MAX_TODOS || !cfg.todos[idx].used ||
      !server.hasArg("visible")) {
    server.send(400, "text/plain", "Invalid todo visibility");
    return;
  }
  webCfg.todoLcdVisible[idx] = server.arg("visible") == "1";
  saveConfig();
  server.send(200, "text/plain", "OK");
}

void handleSettings() {
  if (server.hasArg("cycleSeconds")) {
    float cycleSeconds = server.arg("cycleSeconds").toFloat();
    if (isnan(cycleSeconds) || cycleSeconds < 1.0f || cycleSeconds > 60.0f) {
      server.send(400, "text/plain", "Invalid cycle interval");
      return;
    }
  }
  if (server.hasArg("themeMode"))  cfg.themeMode  = constrain(server.arg("themeMode").toInt(), 0, 2);
  if (server.hasArg("hourFormat")) {
    int hourFormat = server.arg("hourFormat").toInt();
    if (hourFormat != 1 && hourFormat != 2) {
      server.send(400, "text/plain", "Invalid hour format");
      return;
    }
    cfg.hourFormat = hourFormat;
  }
  if (server.hasArg("dayStart"))   cfg.dayStartHour   = constrain(server.arg("dayStart").toInt(), 0, 23);
  if (server.hasArg("nightStart")) cfg.nightStartHour = constrain(server.arg("nightStart").toInt(), 0, 23);
  if (server.hasArg("chimeEnabled")) cfg.chimeEnabled = (server.arg("chimeEnabled") == "1");
  if (server.hasArg("alarmEnabled")) cfg.alarmEnabled = (server.arg("alarmEnabled") == "1");
  if (server.hasArg("alarmHour"))    cfg.alarmHour = constrain(server.arg("alarmHour").toInt(), 0, 23);
  if (server.hasArg("alarmMinute"))  cfg.alarmMinute = constrain(server.arg("alarmMinute").toInt(), 0, 59);
  if (server.hasArg("alarmPattern")) cfg.alarmPattern = constrain(server.arg("alarmPattern").toInt(), 0, 2);
  if (server.hasArg("envWarningsEnabled")) {
    webCfg.envWarningsEnabled = server.arg("envWarningsEnabled") == "1";
  }

  if (server.hasArg("city") && server.arg("city").length() > 0) {
    String newCity = server.arg("city");
    if (newCity != String(cfg.city)) {
      strncpy(cfg.city, newCity.c_str(), sizeof(cfg.city) - 1);
      cfg.city[sizeof(cfg.city) - 1] = '\0';
      if (newCity == String(DEFAULT_CITY)) {
        cityLat = WOLGYE_LAT;
        cityLon = WOLGYE_LON;
      }
      weatherReady = false;
      dustReady = false;
      outdoorWeather = "";
      outdoorTemp = "";
      pm25Value = -1.0;
      pm10Value = -1.0;
      lastWeatherHttpCode = 0;
      lastAirHttpCode = 0;
      lastWeatherUpdateMs = millis() - WEATHER_REFRESH_INTERVAL_MS;
      lastAirUpdateMs = millis() - WEATHER_RETRY_INTERVAL_MS;
    }
  }
  saveConfig();
  updateThemeAndChime();
  server.send(200, "text/plain", "OK");
}

void handleBeep() {
  beep(2200, 180);
  server.send(200, "text/plain", "OK");
}

void handleAlarmStop() {
  stopAlarm();
  server.send(200, "text/plain", "OK");
}

void handleDashboard() {
  server.setContentLength(sizeof(DASHBOARD_PAGE));
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Content-Encoding", "gzip");
  server.send(200, PSTR("text/html; charset=utf-8"), "");

  WiFiClient& client = server.client();
  uint8_t buffer[128];
  unsigned long lastProgressMs = millis();
  for (size_t offset = 0; offset < sizeof(DASHBOARD_PAGE);) {
    size_t chunkLength = sizeof(buffer);
    if (chunkLength > sizeof(DASHBOARD_PAGE) - offset) {
      chunkLength = sizeof(DASHBOARD_PAGE) - offset;
    }
    memcpy_P(buffer, DASHBOARD_PAGE + offset, chunkLength);

    size_t sentInChunk = 0;
    while (sentInChunk < chunkLength) {
      size_t sent = client.write(buffer + sentInChunk, chunkLength - sentInChunk);
      if (sent > 0) {
        sentInChunk += sent;
        lastProgressMs = millis();
      } else if (!client.connected() || millis() - lastProgressMs >= 10000UL) {
        Serial.println(F("Dashboard response ended before all bytes were sent"));
        client.stop();
        return;
      } else {
        delay(1);
      }
      yield();
    }
    offset += chunkLength;
  }
}


// ==========================================
// 12. 초기화 및 메인 루프
// ==========================================
void setup() {
  Serial.begin(115200);
  Serial.println(F("\nBoot: starting"));
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  loadConfig();
  Serial.println(F("Boot: configuration loaded"));

  Wire.begin(D2, D1);  // SDA = D2(GPIO4), SCL = D1(GPIO5)
  lcd.init();
  lcd.backlight();
  initWeatherIcons();
  dht.begin();

  printLcdLine(0, "Digital Clock");
  printLcdLine(1, "WiFi Connecting");
  Serial.println(F("Boot: LCD initialized; connecting to router"));

  WiFi.mode(WIFI_STA);
  WiFi.hostname("digital-clock");
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  int retry = 0;
  while (WiFi.status() != WL_CONNECTED && retry < 30) {
    delay(500);
    Serial.print(".");
    retry++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println(F("\nWiFi connected"));
    String ipAddress = WiFi.localIP().toString();
    Serial.printf("Clock dashboard: http://%s/\n", ipAddress.c_str());
    printLcdLine(0, "Open clock at:");
    printLcdLine(1, ipAddress);

    configTime(9 * 3600, 0, "pool.ntp.org", "time.bora.net", "time.google.com");
    Serial.println(F("Weather and air updates will run after the web server starts"));
    beep(2000, 120);
  } else {
    Serial.printf("\nRouter WiFi connection failed (status %d)\n",
                  static_cast<int>(WiFi.status()));
    printLcdLine(0, "WiFi Failed!");
    printLcdLine(1, "Check WiFi");
    beep(1000, 300);
  }
  wifiWasConnected = WiFi.status() == WL_CONNECTED;
  lastWifiRetryMs = millis();
  lastWeatherUpdateMs = millis();

  Serial.println(F("Boot: registering web routes"));
  // 웹 서버 라우트 등록
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/", HTTP_GET, handleDashboard);
  server.on("/api/schedule/add", HTTP_POST, handleScheduleAdd);
  server.on("/api/schedule/del", HTTP_POST, handleScheduleDel);
  server.on("/api/schedule/toggle", HTTP_POST, handleScheduleToggle);
  server.on("/api/schedule/lcd", HTTP_POST, handleScheduleLcd);
  server.on("/api/todo/add", HTTP_POST, handleTodoAdd);
  server.on("/api/todo/toggle", HTTP_POST, handleTodoToggle);
  server.on("/api/todo/del", HTTP_POST, handleTodoDel);
  server.on("/api/todo/lcd", HTTP_POST, handleTodoLcd);
  server.on("/api/settings", HTTP_POST, handleSettings);
  server.on("/api/beep", HTTP_POST, handleBeep);
  server.on("/api/alarm/stop", HTTP_POST, handleAlarmStop);
  server.begin();
  Serial.println(F("Boot: web server started"));
  Serial.println(F("Local web control enabled; open the clock IP in a browser"));
  lastWeatherUpdateMs = millis() - WEATHER_RETRY_INTERVAL_MS;
  lastAirUpdateMs = millis() - WEATHER_RETRY_INTERVAL_MS;

  updateIndoorSensor();
  updateThemeAndChime();
  Serial.println(F("Boot: entering main loop"));

  lastRefreshMs = millis();
  lastSensorMs  = millis();
  alarmTicker.attach_ms(50, tickAlarm);
}

void loop() {
  server.handleClient();
  updateAlarm();
  unsigned long nowMs = millis();

  bool wifiConnected = WiFi.status() == WL_CONNECTED;
  if (wifiConnected && !wifiWasConnected) {
    wifiWasConnected = true;
    String ipAddress = WiFi.localIP().toString();
    Serial.printf("WiFi reconnected; clock dashboard: http://%s/\n", ipAddress.c_str());
    printLcdLine(0, "Open clock at:");
    printLcdLine(1, ipAddress);
    configTime(9 * 3600, 0, "pool.ntp.org", "time.bora.net", "time.google.com");
    lastWeatherUpdateMs = millis() - WEATHER_RETRY_INTERVAL_MS;
    lastAirUpdateMs = millis() - WEATHER_RETRY_INTERVAL_MS;
  } else if (!wifiConnected) {
    if (wifiWasConnected) {
      Serial.println(F("WiFi connection lost"));
      wifiWasConnected = false;
    }
    if (nowMs - lastWifiRetryMs >= WIFI_RETRY_INTERVAL_MS) {
      lastWifiRetryMs = nowMs;
      Serial.printf("Retrying configured WiFi (status %d)\n",
                    static_cast<int>(WiFi.status()));
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
  }

  unsigned long weatherInterval =
      weatherReady && lastWeatherHttpCode == HTTP_CODE_OK
          ? WEATHER_REFRESH_INTERVAL_MS
          : WEATHER_RETRY_INTERVAL_MS;
  bool externalRequestStarted = false;
  if (WiFi.status() == WL_CONNECTED &&
      nowMs - lastWeatherUpdateMs >= weatherInterval) {
    unsigned long weatherStartedMs = millis();
    updateOutdoorWeather();
    lastWeatherUpdateMs = millis();
    externalRequestStarted = true;
    Serial.printf("Weather refresh took %lu ms (weather HTTP %d, air HTTP %d)\n",
                  millis() - weatherStartedMs, lastWeatherHttpCode, lastAirHttpCode);
  }

  unsigned long airInterval =
      dustReady && lastAirHttpCode == HTTP_CODE_OK
          ? WEATHER_REFRESH_INTERVAL_MS
          : WEATHER_RETRY_INTERVAL_MS;
  if (!externalRequestStarted && WiFi.status() == WL_CONNECTED && weatherReady &&
      millis() - lastAirUpdateMs >= airInterval) {
    unsigned long airStartedMs = millis();
    updateAirPollution();
    lastAirUpdateMs = millis();
    Serial.printf("Air refresh took %lu ms (air HTTP %d)\n",
                  millis() - airStartedMs, lastAirHttpCode);
  }

  if (nowMs - lastSensorMs >= SENSOR_INTERVAL_MS) {
    lastSensorMs = nowMs;
    updateIndoorSensor();
  }

  if (nowMs - lastRefreshMs >= REFRESH_INTERVAL_MS) {
    lastRefreshMs = nowMs;
    updateThemeAndChime();
    showClockPage();
  }

}
