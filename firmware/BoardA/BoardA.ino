/*
 * AI Smart Home · 보드 A (ESP32-WROOM-32)
 * 센서, TFT, 앱 블루투스, 자동모드를 담당한다. 장치 명령은 UART로 보드 B에 보내고,
 * B가 돌려준 STATE2를 화면과 앱에 반영한다.
 *
 * 센서 GPIO: DHT22 33 / IR 35 / 빗물 36 / 조도 34 / 경고등 27
 * DS1302: DAT 32 / CLK 14 / CE 13
 * TFT_eSPI 설정: MOSI 23 / MISO 19 / SCK 18 / CS 15 / DC 2 / RST 4
 * 정전식 터치(I2C): SDA 21 / SCL 22 / RST 16 / INT 17
 * UART: A TX25 → B RX26, B TX25 → A RX26. 보드와 외부 전원은 GND를 공유한다.
 */
#include <WiFi.h>
#include <TFT_eSPI.h>
#include <time.h>
#include "BluetoothSerial.h"
#include <DHT.h>
#include <Wire.h>
#include <ThreeWire.h>
#include <RtcDS1302.h>
#include <Preferences.h>

// Wi-Fi와 화면

// NTP 동기화에 쓸 Wi-Fi 정보.
const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";

String oldWiFiStatus = "";
TFT_eSPI tft = TFT_eSPI();

// 앱 블루투스
BluetoothSerial SerialBT;

// 수신 데이터가 나뉘어 들어와도 줄바꿈까지 모아서 처리한다.
String btBuf = "";
String usbBuf = "";

#define DHTPIN 33
#define DHTTYPE DHT22
DHT dht(DHTPIN, DHTTYPE);

// 조도 센서
#define LIGHT_SENSOR_PIN 34
int lightValue = 0;

// DS1302 시계
#define RTC_DAT_PIN 32
#define RTC_CLK_PIN 14
#define RTC_RST_PIN 13

// 빗물 센서
#define RAIN_SENSOR_PIN 36

int rainValue = 0;

// AO가 기준보다 낮으면 RAIN. 경계값은 센서 실측값에 맞춰 조정한다.
const int RAIN_THRESHOLD = 3000;
bool rainDetected = false;

unsigned long lastRainRead = 0;
const unsigned long rainInterval = 500;

ThreeWire rtcWire(RTC_DAT_PIN, RTC_CLK_PIN, RTC_RST_PIN);
RtcDS1302<ThreeWire> rtc(rtcWire);

// 적외선 센서와 경고등
#define IR_SENSOR_PIN 35
#define WARNING_LED_PIN 27
// 현재 사용 중인 IR 모듈은 감지하면 LOW를 보낸다.
const int IR_DETECTED_LEVEL = LOW;
bool intrusionDetected = false;
bool oldIntrusionState = false;

// 보드 B와의 UART 통신

HardwareSerial BoardLink(2);
String boardBuf;
bool boardOverflow = false;
bool remoteKnown = false;

// STATE2 순서: 조명 5개, 팬, 서보 4개 자리. 마지막은 기존 형식 호환용.
// remoteValid는 항목별 UNKNOWN 여부, boardFresh()는 상태 줄이 최근에 도착했는지 확인한다.
bool remoteState[10] = {};
bool remoteValid[10] = {};
unsigned long lastBoardState = 0;
uint32_t boardStateSequence = 0;
unsigned long lastBoardPoll = 0;


// 마지막 정상 STATE2를 받은 지 4초가 지나면 상태를 UNKNOWN으로 표시한다.
bool boardFresh() {
  return remoteKnown && (millis() - lastBoardState <= 4000);
}


String remoteText(int i) {
  if (!boardFresh() || !remoteValid[i]) return "UNKNOWN";
  return remoteState[i] ? "ON" : "OFF";
}


// 항목 10개를 전부 확인한 다음 상태를 한꺼번에 갱신한다.
void readBoardMessages() {
  while (BoardLink.available()) {
    char c = (char)BoardLink.read();
    if (c == '\n') {
      boardBuf.trim();
      if (!boardOverflow && boardBuf.startsWith("STATE2:")) {
        String payload = boardBuf.substring(7);
        bool parsed[10] = {}, known[10] = {};
        bool valid = true;
        int start = 0;
        for (int i = 0; i < 10; i++) {
          int end = payload.indexOf(',', start);
          if ((i < 9 && end < 0) || (i == 9 && end >= 0)) { valid=false; break; }
          String token = end < 0 ? payload.substring(start) : payload.substring(start,end);
          if (token == "UNKNOWN") known[i] = false;
          else if (token == (i < 6 ? "ON" : "OPEN")) { known[i]=true; parsed[i]=true; }
          else if (token == (i < 6 ? "OFF" : "CLOSED")) { known[i]=true; parsed[i]=false; }
          else { valid=false; break; }
          start=end+1;
        }
        if (valid) {
          for(int i=0;i<10;i++) {remoteState[i]=parsed[i]; remoteValid[i]=known[i];}
          remoteKnown=true;
          lastBoardState=millis();
          ++boardStateSequence;
        }
      } else if (!boardOverflow && boardBuf.length()) Serial.println("Board B: " + boardBuf);
      boardBuf=""; boardOverflow=false;
    } else if(c!='\r' && !boardOverflow) {
      // 너무 긴 줄은 끝까지 버린다. 잘린 뒷부분이 새 메시지로 들어오는 걸 막는다.
      if(boardBuf.length()<220) boardBuf+=c;
      else {boardBuf="";boardOverflow=true;}
    }
  }
}


// 서보 인덱스 0은 현관문, 1과 2는 창문. 인덱스 3은 호환용 자리다.
String servoText(int i) {
  if(!boardFresh() || !remoteValid[6+i]) return "UNKNOWN";
  return remoteState[6+i] ? "OPEN" : "CLOSED";
}

// 한국 표준시 (UTC+9)
const long gmtOffset_sec = 9 * 3600;
const int daylightOffset_sec = 0;
struct tm timeinfo;
String oldTime = "";

bool ntpSyncedToRtc = false;

float temperature = 0.0;
float humidity = 0.0;
bool sensorValid = false;
unsigned long lastSensorRead = 0;
const unsigned long sensorInterval = 2500;

// 자동모드 설정

// 예약 시각과 대상은 NVS에 저장한다. 마지막 이벤트는 재부팅하면 초기화된다.
Preferences autoPrefs;
bool autoStorageReady = false;
bool sleepEnabled = false, rainAutoEnabled = false;

// 앱 자동 화면을 닫거나 12초간 유지 신호가 없으면 세션을 종료한다.
bool autoSessionActive = false;
unsigned long lastAutoHeartbeat = 0;
constexpr unsigned long AUTO_HEARTBEAT_TIMEOUT_MS = 12000;
bool autoStopPending = false, autoStopTimeoutReported = false;
unsigned long autoStopSince = 0, lastAutoStopSend = 0;
uint32_t autoStopStateSequence = 0;
String autoStopAck;
void beginAutoStop(const String &reason, const String &ack);
void updateAutoStop();
void checkAutoSession();

bool fanAutoEnabled = false;
constexpr float FAN_HUMIDITY_THRESHOLD = 70.0f;
String lastFanAutoOutput;

// sleepMask는 조명 선택을 비트로 저장한다. 예를 들어 1·3·5번을 고르면 21이다.
uint8_t sleepHour = 23, sleepMinute = 30, sleepMask = 0;

// 마지막 예약 실행일(YYYYMMDD). 같은 날 다시 실행되는 걸 막는 데 쓴다.
uint32_t lastSleepDate = 0;
bool rtcTrustedForAuto = false;

// sleepPendingMask에는 이번 예약에서 아직 OFF 확인을 못 받은 조명만 남긴다.
uint8_t sleepPendingMask = 0;
unsigned long sleepPendingSince = 0, lastSleepRetry = 0;
bool rainSampleKnown = false;
String lastAutoEvent = "NONE";

void autoReply(const String &message);
void sendAutoState();
void sendFanAutoState();
void loadAutoSettings();

bool saveAutoSettings(bool enabled, uint8_t hour, uint8_t minute,
                      uint8_t mask, bool rainEnabled);
bool handleAutoCommand(const String &cmd);
void updateAutomation();
void updateSleepDelivery();
bool closeRainWindows();
bool sleepLightLocked(int index);
bool readAutoTime(uint32_t &date, uint8_t &hour, uint8_t &minute);

// 초기화와 화면 갱신 함수
void drawSensorPanel();
void readAndSendSensor();
void setupActuators();
void readBluetoothCommands();
void readUsbCommands();
void handleCommand(String cmd);
void updateIntrusionSensor();
void updateClockDisplay();
void updateRainSensor();
void updateWiFiStatusDisplay();

void setupTouch();
void updateTouchUI();

// 부팅 초기화

// Wi-Fi는 최대 15초만 기다린다. 연결이 안 돼도 블루투스와 센서 기능은 시작한다.
void setup() {
  Serial.begin(115200);
  delay(300);
  BoardLink.begin(115200, SERIAL_8N1, 26, 25);

  rtc.Begin();
  rtcTrustedForAuto = rtc.IsDateTimeValid() && rtc.GetIsRunning();
  loadAutoSettings();
  rtc.SetIsWriteProtected(false);
  if (!rtc.GetIsRunning()) rtc.SetIsRunning(true);

  // RTC 시간이 유효하지 않을 때만 스케치를 컴파일한 시각을 넣는다.
  if (!rtc.IsDateTimeValid()) {
    RtcDateTime compiledTime(__DATE__, __TIME__);
    rtc.SetDateTime(compiledTime);
  }
  if (!rtc.IsDateTimeValid()) {
    Serial.println("RTC 시간이 유효하지 않습니다.");
  }


  pinMode(RAIN_SENSOR_PIN, INPUT);
  pinMode(LIGHT_SENSOR_PIN, INPUT);


  pinMode(IR_SENSOR_PIN, INPUT);
  pinMode(WARNING_LED_PIN, OUTPUT);
  digitalWrite(WARNING_LED_PIN, LOW);

  dht.begin();

  SerialBT.begin("AI_Smart_Home_BoardA");
  Serial.println("Bluetooth 시작: AI_Smart_Home_BoardA");

  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(MC_DATUM);

  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("AI SMART HOME", tft.width() / 2, 25, 4);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString("Wi-Fi Connecting...", tft.width() / 2, 55, 2);

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 15000) {
    delay(500);
    Serial.print(".");
  }

  tft.fillRect(0, 40, tft.width(), 30, TFT_BLACK);

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWi-Fi Connected!");
    tft.setTextColor(TFT_GREEN, TFT_BLACK);
    tft.drawString("Wi-Fi Connected", tft.width() / 2, 55, 2);
    configTime(gmtOffset_sec, daylightOffset_sec,
               "pool.ntp.org", "time.nist.gov");
  } else {
    Serial.println("\nWi-Fi 연결 실패. Bluetooth/센서 제어는 계속 실행됩니다.");
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.drawString("Wi-Fi Failed", tft.width() / 2, 55, 2);
  }

  setupActuators();
  beginAutoStop("BOOT", "");
  setupTouch();
  drawSensorPanel();

  Serial.println("초기화 완료");
  Serial.println("명령 예시: LED1:ON / SERVO1:OPEN");
}

// 보드 B 초기 상태 요청

void setupActuators() {
  BoardLink.println("GET:STATE");
}

// 예약 시각의 1분 동안과 OFF 확인 대기 중에는 예약 대상 조명을 켤 수 없다.
bool sleepLightLocked(int index) {
  const uint8_t bit = 1u << index;
  if (sleepPendingMask & bit) return true;
  if (!sleepEnabled || !(sleepMask & bit)) return false;
  uint32_t date;
  uint8_t hour, minute;
  return readAutoTime(date, hour, minute) && hour == sleepHour && minute == sleepMinute;
}

// 앱·USB·TFT 명령 처리

// AUTO 명령은 A에서 처리하고, 장치 명령은 조건을 확인한 뒤 B에 넘긴다.
void handleCommand(String cmd) {
  cmd.trim();
  cmd.toUpperCase();
  if (cmd.length() == 0) return;

  if (handleAutoCommand(cmd)) return;

  int sep = cmd.indexOf(':');
  if (sep < 0) {
    Serial.println("명령 형식 오류. 예: LED1:ON");
    return;
  }

  String dev = cmd.substring(0, sep);
  String val = cmd.substring(sep + 1);
  val.trim();
  const bool isSingleLight =
      dev.length() == 4 && dev.startsWith("LED") &&
      dev[3] >= '1' && dev[3] <= '5';
  const bool isAllLights = dev == "LEDALL";

  if ((isSingleLight || isAllLights) &&
      (val.startsWith("RGB:") || val.startsWith("SCENE:"))) {
    const int firstLight = isAllLights ? 0 : dev[3] - '1';
    const int lastLight = isAllLights ? 4 : firstLight;

    // RGB나 프리셋으로도 조명이 켜질 수 있으므로 취침 예약 잠금을 확인한다.
    for (int i = firstLight; i <= lastLight; ++i) {
      if (sleepLightLocked(i)) {
        autoReply(String("@AUTO:ERR:SLEEP_LOCK:LED") + String(i + 1));
        return;
      }
    }

    if (!boardFresh()) {
      autoReply("@AUTO:ERR:BOARD_B_STALE");
      return;
    }

    // RGB 범위와 프리셋 이름은 보드 B에서 검사한다.
    const String command = dev + ":" + val;
    BoardLink.println(command);
    Serial.println("Forwarded to Board B: " + command);
    return;
  }
  bool remoteDevice = dev == "LED1" || dev == "LED2" || dev == "LED3" || dev == "LED4" || dev == "LED5" || dev == "FAN1";
  if (remoteDevice) {
    if (val != "ON" && val != "OFF") {
      Serial.println("Remote command rejected: ON/OFF only.");
      return;
    }
    // 자동모드 종료 때 팬 OFF 응답이 올 때까지 팬 ON을 막는다.
    if (dev == "FAN1" && val == "ON" && autoStopPending) {
      autoReply("@AUTO:ERR:STOP_PENDING"); return;
    }
    if (dev == "FAN1" && fanAutoEnabled) {
      autoReply("@AUTO:ERR:FAN_AUTO_ACTIVE");
      return;
    }
    if (dev.startsWith("LED") && val == "ON" && sleepLightLocked(dev[3] - '1')) {
      autoReply("@AUTO:ERR:SLEEP_LOCK:" + dev);
      return;
    }
    if (!boardFresh()) {
      autoReply("@AUTO:ERR:BOARD_B_STALE");
      return;
    }
    BoardLink.println(dev + ":" + val);
    Serial.println("Forwarded to Board B: " + dev + ":" + val);
    // 화면 상태는 B의 다음 STATE2를 받아 갱신한다.
    return;
  }

  if (dev.startsWith("SERVO") && dev.length()==6) {
    int idx=dev[5]-'1';
    if(idx<0 || idx>3) return;
    bool numeric=val.length()>0 && val.length()<=3;
    for(unsigned int i=0;i<val.length();i++) if(!isDigit(val[i])) numeric=false;
    if(val!="OPEN" && val!="CLOSE" && !(numeric && val.toInt()<=180)) return;
    // 비 감지 자동모드가 켜져 있으면 창문 열기와 각도 변경을 막는다. 현관문은 별도로 처리한다.
    if(idx>0 && rainAutoEnabled && val!="CLOSE") {
      rainValue=analogRead(RAIN_SENSOR_PIN);
      rainDetected=rainValue<RAIN_THRESHOLD;
      rainSampleKnown=true;
      if(rainDetected) {
        autoReply("@AUTO:ERR:RAIN_LOCK:SERVO"+String(idx+1));
        return;
      }
    }
    if(!boardFresh()) {autoReply("@AUTO:ERR:BOARD_B_STALE");return;}
    BoardLink.println(dev+":"+val);
    return;
  }

  Serial.print("알 수 없는 명령: ");
  Serial.println(cmd);
}

// 블루투스 명령 수신

// 앱에서 SendText로 명령을 보낼 때는 끝에 LF를 붙인다.
// 이 버퍼는 60자를 넘으면 비워진다.
void readBluetoothCommands() {
  while (SerialBT.available()) {
    char c = (char)SerialBT.read();
    if (c == '\n') {
      if (btBuf.length() > 0) {
        handleCommand(btBuf);
        btBuf = "";
      }
    } else if (c != '\r') {
      btBuf += c;
      if (btBuf.length() > 60) {
        Serial.println("Bluetooth 명령 길이 초과. 버퍼 초기화");
        btBuf = "";
      }
    }
  }
}

// USB 명령 수신

// RTC:SET:YYYY-MM-DD HH:MM:SS에 한국 시각을 넣어 보낸다.
void setRtcFromUsb(const String &value) {
  if (value.length() != 19) {
    Serial.println("ERR:RTC_FORMAT (YYYY-MM-DD HH:MM:SS)");
    return;
  }

  for (int i = 0; i < 19; i++) {
    const char c = value[i];
    const bool valid = (i == 4 || i == 7) ? c == '-' :
                       i == 10 ? c == ' ' :
                       (i == 13 || i == 16) ? c == ':' :
                       c >= '0' && c <= '9';
    if (!valid) {
      Serial.println("ERR:RTC_FORMAT (YYYY-MM-DD HH:MM:SS)");
      return;
    }
  }

  const int year = value.substring(0, 4).toInt();
  const int month = value.substring(5, 7).toInt();
  const int day = value.substring(8, 10).toInt();
  const int hour = value.substring(11, 13).toInt();
  const int minute = value.substring(14, 16).toInt();
  const int second = value.substring(17, 19).toInt();
  if (year < 2000 || year > 2099 || month < 1 || month > 12 ||
      day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59) {
    Serial.println("ERR:RTC_DATE");
    return;
  }
  const uint8_t daysInMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const int maxDay = daysInMonth[month - 1] + (month == 2 && year % 4 == 0);
  if (day > maxDay) {
    Serial.println("ERR:RTC_DATE");
    return;
  }

  RtcDateTime requested(year, month, day, hour, minute, second);
  rtc.SetIsWriteProtected(false);
  if (!rtc.GetIsRunning()) rtc.SetIsRunning(true);
  rtc.SetDateTime(requested);

  RtcDateTime actual = rtc.GetDateTime();
  const uint32_t expectedSeconds = requested.TotalSeconds();
  const uint32_t actualSeconds = actual.TotalSeconds();
  rtcTrustedForAuto = rtc.GetIsRunning() && rtc.IsDateTimeValid() &&
      actualSeconds >= expectedSeconds && actualSeconds - expectedSeconds <= 2;
  if (rtcTrustedForAuto) Serial.println("ACK:RTC:SET");
  else Serial.println("ERR:RTC_VERIFY");
}

// 시리얼 모니터는 115200 baud, 줄 끝은 Newline으로 설정한다.
void readUsbCommands() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      if (usbBuf.length() > 0) {
        usbBuf.trim();
        if (usbBuf.startsWith("RTC:SET:")) {
          setRtcFromUsb(usbBuf.substring(8));
        } else if (usbBuf.length() > 0) {
          handleCommand(usbBuf);
        }
        usbBuf = "";
      }
    } else if (c != '\r') {
      usbBuf += c;
      if (usbBuf.length() > 60) usbBuf = "";
    }
  }
}

// 메인 루프

void loop() {
  readBoardMessages();
  // B의 주기 보고와 별개로 1초마다 상태를 요청한다.
  if (millis() - lastBoardPoll >= 1000) {
    lastBoardPoll = millis();
    BoardLink.println("GET:STATE");
  }
  updateRainSensor();
  readBluetoothCommands();
  readUsbCommands();
  updateIntrusionSensor();
  updateAutomation();

  if (millis() - lastSensorRead >= sensorInterval) {
    lastSensorRead = millis();
    readAndSendSensor();
  }

  updateClockDisplay();
  updateTouchUI();
  delay(2);
  updateWiFiStatusDisplay();
}

// 침입 감지와 부저

// IR에 물체가 감지되면 A의 경고등을 켜고 B에 부저 명령을 보낸다.
void updateIntrusionSensor() {
  static unsigned long lastAlarmSend = 0;
  static bool firstAlarmSend = true;
  intrusionDetected = (digitalRead(IR_SENSOR_PIN) == IR_DETECTED_LEVEL);
  digitalWrite(WARNING_LED_PIN, intrusionDetected ? HIGH : LOW);

  bool changed = intrusionDetected != oldIntrusionState;
  // 감지 상태가 그대로여도 0.5초마다 보낸다. B는 3초 넘게 못 받으면 부저를 끈다.
  if (firstAlarmSend || changed || millis() - lastAlarmSend >= 500) {
    BoardLink.println(intrusionDetected ? "ALARM:ON" : "ALARM:OFF");
    lastAlarmSend = millis();
    firstAlarmSend = false;
  }
  if (changed) {
    Serial.println(intrusionDetected ? "IR detected -> B ALARM:ON"
                                     : "IR clear -> B ALARM:OFF");
    oldIntrusionState = intrusionDetected;
    drawSensorPanel();
  }
}

// RTC 시간 동기화


// TFT에 표시할 시각은 uiClock()에서 읽고, 여기서는 NTP 시간을 RTC에 맞춘다.
void updateClockDisplay() {
  if (WiFi.status() == WL_CONNECTED && !ntpSyncedToRtc) {
    if (getLocalTime(&timeinfo, 10)) {
      RtcDateTime ntpTime(
        timeinfo.tm_year + 1900,
        timeinfo.tm_mon + 1,
        timeinfo.tm_mday,
        timeinfo.tm_hour,
        timeinfo.tm_min,
        timeinfo.tm_sec);

      rtc.SetDateTime(ntpTime);
      RtcDateTime verified = rtc.GetDateTime();
      // RTC에 쓴 값을 다시 읽어 오차가 2초 이내인지 확인한다.
      uint32_t expected = ntpTime.TotalSeconds();
      uint32_t actual = verified.TotalSeconds();
      ntpSyncedToRtc = rtc.IsDateTimeValid() &&
        (actual >= expected ? actual - expected : expected - actual) <= 2;
      if (ntpSyncedToRtc) rtcTrustedForAuto = true;

      Serial.println("NTP 시간을 DS1302에 동기화했습니다.");
    }
  }

  if (!rtc.IsDateTimeValid()) {
    Serial.println("DS1302 시간이 유효하지 않습니다.");
    return;
  }

  RtcDateTime now = rtc.GetDateTime();

}

// 센서값과 장치 상태를 앱에 전송

// 온습도와 조도를 2.5초마다 읽는다. DHT22 읽기에 실패하면 UNKNOWN을 보낸다.
void readAndSendSensor() {
  lightValue = analogRead(LIGHT_SENSOR_PIN);
  float h = dht.readHumidity();
  float t = dht.readTemperature();

  if (isnan(h) || isnan(t)) {
    Serial.println("DHT22 읽기 실패");
    sensorValid=false;
  } else {
    temperature=t; humidity=h; sensorValid=true;
  }

  // 앱 CSV 14개 순서: 온도, 습도, 조도, 현관문, 빗물, 조명 1~5, 창문 1~3, 팬.
  String data = (sensorValid ? String(temperature, 1) : String("UNKNOWN")) + "," + (sensorValid ? String(humidity, 1) : String("UNKNOWN")) + "," + String(lightValue) + "," + servoText(0) + "," + (rainDetected ? "RAIN" : "DRY");

  for (int i = 0; i < 5; i++) {
    data += ",";
    data += remoteText(i);
  }

  // 창문 3은 호환용이다. 앱에서 팬을 읽는 14번째 자리가 밀리지 않게 둔다.
  for (int i = 1; i < 4; i++) {
    data += ",";
    data += servoText(i);
  }

  data += ",";
  data += remoteText(5);

  SerialBT.println(data);

  Serial.print("센서 전송: ");
  Serial.println(data);

  drawSensorPanel();
}


// 예전 호출 위치에 남겨 둔 함수들. 실제 화면 갱신은 updateTouchUI()에서 한다.
void drawSensorPanel() {}
void updateWiFiStatusDisplay() {}

// 빗물 센서

// 0.5초마다 값을 읽고, 창문을 닫을지는 updateAutomation()에서 판단한다.
void updateRainSensor() {
  if (millis() - lastRainRead < rainInterval) {
    return;
  }

  lastRainRead = millis();

  rainValue = analogRead(RAIN_SENSOR_PIN);

  rainDetected = (rainValue < RAIN_THRESHOLD);
  rainSampleKnown = true;

  Serial.print("Rain AO = ");
  Serial.print(rainValue);
  Serial.print(" / Status = ");
  Serial.println(rainDetected ? "RAIN" : "DRY");
}

// 자동모드

// 앱에서 @AUTO:로 시작하는 메시지는 센서 CSV와 따로 처리한다.
void autoReply(const String &message) {
  Serial.println(message);
  SerialBT.println(message);
}


// NVS의 home-auto에서 예약 설정을 읽는다.
// 저장 순서: 버전, 예약 ON/OFF, 시, 분, 조명 마스크, 빗물 ON/OFF, 검사 표식.
void loadAutoSettings() {
  autoStorageReady = autoPrefs.begin("home-auto", false);
  if (!autoStorageReady) { Serial.println("Automation NVS unavailable"); return; }
  uint8_t saved[7] = {};
  if (autoPrefs.getBytesLength("config") == sizeof(saved) &&
      autoPrefs.getBytes("config", saved, sizeof(saved)) == sizeof(saved) &&
      saved[0] == 1 && saved[1] <= 1 && saved[2] < 24 && saved[3] < 60 &&
      saved[4] <= 31 && saved[5] <= 1 && saved[6] == 0xA5 &&
      (!saved[1] || saved[4])) {
    // 부팅 후에는 시간과 대상만 복원한다. 자동 제어는 앱에서 다시 켜야 한다.
    sleepEnabled = false; sleepHour = saved[2]; sleepMinute = saved[3];
    sleepMask = saved[4]; rainAutoEnabled = false;
  }
  lastSleepDate = autoPrefs.getUInt("sleepDate", 0);
}


// NVS에 저장이 끝난 뒤에만 실행 중인 설정을 바꾼다.
bool saveAutoSettings(bool enabled, uint8_t hour, uint8_t minute,
                      uint8_t mask, bool rainEnabled) {
  uint8_t saved[7] = {1, (uint8_t)enabled, hour, minute, mask,
                      (uint8_t)rainEnabled, 0xA5};
  if (!autoStorageReady ||
      autoPrefs.putBytes("config", saved, sizeof(saved)) != sizeof(saved)) {
    autoReply("@AUTO:ERR:STORAGE");
    return false;
  }
  sleepEnabled = enabled; sleepHour = hour; sleepMinute = minute;
  sleepMask = mask; rainAutoEnabled = rainEnabled;
  return true;
}


// RTC가 동작 중이고 예약에 쓸 수 있는 시각인지 확인한다.
bool readAutoTime(uint32_t &date, uint8_t &hour, uint8_t &minute) {
  if (!rtcTrustedForAuto || !rtc.GetIsRunning() || !rtc.IsDateTimeValid()) return false;
  RtcDateTime now = rtc.GetDateTime();
  RtcDateTime buildTime(__DATE__, __TIME__);
  if (!now.IsValid() || now.TotalSeconds() < buildTime.TotalSeconds()) return false;
  date = (uint32_t)now.Year() * 10000 + now.Month() * 100 + now.Day();
  hour = now.Hour(); minute = now.Minute();
  return true;
}


// 팬 자동 설정과 B가 보고한 팬 출력 상태를 함께 보낸다.
void sendFanAutoState() {
  lastFanAutoOutput = remoteText(5);
  autoReply(String("@AUTO:FAN:STATE:") + (fanAutoEnabled ? "ON:" : "OFF:") +
            lastFanAutoOutput);
}

// STATE의 조명 대상은 목록 대신 숫자 마스크로 보낸다. ACK는 명령 응답, EVENT는 실행 알림, LAST는 마지막 이벤트.
void sendAutoState() {
  uint32_t date; uint8_t hour, minute;
  bool clockOK = readAutoTime(date, hour, minute);
  autoReply("@AUTO:STATE:SLEEP:" + String(sleepEnabled ? 1 : 0) + ":" +
    String(sleepHour) + ":" + String(sleepMinute) + ":" + String(sleepMask) +
    ":RAIN:" + String(rainAutoEnabled ? 1 : 0) + ":CLOCK:" +
    String(clockOK ? "OK" : "INVALID") + ":B:" + String(boardFresh() ? "OK" : "STALE"));
  autoReply("@AUTO:LAST:" + lastAutoEvent);
  sendFanAutoState();
}


// 자동 설정을 해제한 뒤 B가 팬 OFF를 보고할 때까지 다시 요청한다.
void beginAutoStop(const String &reason, const String &ack) {
  autoSessionActive = false;
  fanAutoEnabled = false;
  sleepPendingMask = 0;
  const bool settingsWereOn = sleepEnabled || rainAutoEnabled;
  sleepEnabled = false;
  rainAutoEnabled = false;
  if (settingsWereOn) saveAutoSettings(false, sleepHour, sleepMinute, sleepMask, false);
  // 설정 저장에 실패해도 RAM의 자동 제어는 끈다.
  sleepEnabled = false; rainAutoEnabled = false;
  if (ack.length()) autoStopAck = ack;
  if (!autoStopPending) {
    autoStopPending = true;
    autoStopTimeoutReported = false;
    autoStopSince = millis();
    autoStopStateSequence = boardStateSequence;
    lastAutoStopSend = millis();
    BoardLink.println("FAN1:OFF");
    BoardLink.println("GET:STATE");
    lastAutoEvent = "STOP:" + reason;
    autoReply("@AUTO:EVENT:" + lastAutoEvent);
  }
  sendAutoState();
}

void updateAutoStop() {
  if (!autoStopPending) return;
  // 팬 정지 요청을 보낸 뒤에 도착한 STATE2로만 OFF를 확인한다.
  if (boardStateSequence != autoStopStateSequence && boardFresh() &&
      remoteValid[5] && !remoteState[5]) {
    autoStopPending = false;
    lastAutoEvent = "STOP:OUTPUT_OFF_CONFIRMED";
    autoReply("@AUTO:EVENT:" + lastAutoEvent);
    sendAutoState();
    if (autoStopAck.length()) autoReply(autoStopAck);
    autoStopAck = "";
    return;
  }
  if (millis() - lastAutoStopSend >= 1000) {
    lastAutoStopSend = millis();
    BoardLink.println("FAN1:OFF");
    BoardLink.println("GET:STATE");
  }
  if (!autoStopTimeoutReported && millis() - autoStopSince >= 8000) {
    autoStopTimeoutReported = true;
    autoReply("@AUTO:ERR:STOP_TIMEOUT"); // 시간 초과를 알린 뒤에도 팬 정지 요청은 계속한다.
  }
}

void checkAutoSession() {
  if (autoSessionActive && millis() - lastAutoHeartbeat >= AUTO_HEARTBEAT_TIMEOUT_MS)
    beginAutoStop("HEARTBEAT_TIMEOUT", "");
}

bool handleAutoCommand(const String &cmd) {
  if (!cmd.startsWith("AUTO:")) return false;
  checkAutoSession(); // 늦게 도착한 PING이 끝난 세션을 되살리지 않도록 만료부터 확인한다.
  if (cmd == "AUTO:ENTER" || cmd == "AUTO:MODE:AUTO") {
    if (autoStopPending) { autoReply("@AUTO:ERR:STOP_PENDING"); return true; }
    autoSessionActive = true;
    lastAutoHeartbeat = millis();
    autoReply("@AUTO:ACK:ENTER");
    sendAutoState();
    return true;
  }
  if (cmd == "AUTO:PING") {
    if (!autoSessionActive) { autoReply("@AUTO:ERR:NO_SESSION"); return true; }
    lastAutoHeartbeat = millis();
    autoReply("@AUTO:ACK:PING");
    return true;
  }
  if (cmd == "AUTO:EXIT") {
    beginAutoStop("EXIT", "@AUTO:ACK:EXIT"); return true;
  }
  // GET과 OFF는 세션을 열지 않는다. ON은 ENTER 뒤에만 받는다.
  if ((cmd == "AUTO:FAN:ON" || cmd == "AUTO:RAIN:ON" ||
       cmd.startsWith("AUTO:SLEEP:ON:")) && !autoSessionActive) {
    autoReply("@AUTO:ERR:NO_SESSION"); return true;
  }
  if (cmd == "AUTO:GET") { sendAutoState(); return true; }
  if (cmd == "AUTO:FAN:GET" || cmd == "AUTO:FAN:ON" || cmd == "AUTO:FAN:OFF") {
    if (cmd != "AUTO:FAN:GET") fanAutoEnabled = cmd == "AUTO:FAN:ON";
    if (cmd == "AUTO:FAN:OFF") BoardLink.println("FAN1:OFF");
    sendFanAutoState();
    return true;
  }
if (cmd == "AUTO:MODE:MANUAL" || cmd == "AUTO:MODE:AI") {
  const bool manual = (cmd == "AUTO:MODE:MANUAL");

  // 수동 모드로 돌아갈 때 종료할 자동 기능이 없으면 수동으로 켠 팬을 유지한다.
  if (manual && !autoSessionActive && !autoStopPending &&
      !fanAutoEnabled && !sleepEnabled && !rainAutoEnabled) {
    autoReply("@AUTO:ACK:MODE:MANUAL");
    sendAutoState();
    return true;
  }

  beginAutoStop(
    manual ? "MANUAL" : "AI",
    manual ? "@AUTO:ACK:MODE:MANUAL" : "@AUTO:ACK:MODE:AI"
  );
  return true;
}

  // 예약을 끄면 다음 실행과 남은 재시도가 취소된다.
  if (cmd == "AUTO:SLEEP:OFF") {
    if (saveAutoSettings(false, sleepHour, sleepMinute, sleepMask, rainAutoEnabled)) {
      sleepPendingMask = 0;
      autoReply("@AUTO:ACK:SLEEP:OFF");
      sendAutoState();
    }
    return true;
  }
  if (cmd == "AUTO:RAIN:ON" || cmd == "AUTO:RAIN:OFF") {
    bool enable = cmd.endsWith(":ON");
    if (saveAutoSettings(sleepEnabled, sleepHour, sleepMinute, sleepMask, enable)) {
      autoReply(String("@AUTO:ACK:RAIN:") + (enable ? "ON" : "OFF"));
      // 자동모드를 켤 때 이미 비가 감지되면 바로 창문을 닫아야 한다.
      rainValue = analogRead(RAIN_SENSOR_PIN);
      rainDetected = rainValue < RAIN_THRESHOLD;
      rainSampleKnown = true;
      if (enable && rainDetected) closeRainWindows();
      sendAutoState();
    }
    return true;
  }
  if (cmd.startsWith("AUTO:SLEEP:ON:")) {
    // 입력 예: AUTO:SLEEP:ON:23:30:1,3,5
    String args = cmd.substring(14);
    int a = args.indexOf(':');
    int b = args.indexOf(':', a + 1);
    bool valid = a == 2 && b == 5 && args.indexOf(':', b + 1) < 0;
    if (valid) {
      for (int i = 0; i < 5; i++)
        if (i != 2 && !isDigit(args[i])) valid = false;
    }
    int hour = valid ? args.substring(0, a).toInt() : -1;
    int minute = valid ? args.substring(a + 1, b).toInt() : -1;
    uint8_t mask = 0;
    String targets = valid ? args.substring(b + 1) : "";
    valid = valid && hour < 24 && minute < 60 && targets.length() > 0;
    for (unsigned int i = 0; valid && i < targets.length(); i++) {
      // 조명 번호는 공백 없이 쉼표로 구분한다. 같은 번호를 두 번 넣을 수 없다.
      if (i % 2 == 0) {
        char c = targets[i];
        if (c < '1' || c > '5') { valid = false; break; }
        uint8_t bit = 1u << (c - '1');
        if (mask & bit) { valid = false; break; }
        mask |= bit;
      } else if (targets[i] != ',') valid = false;
    }
    valid = valid && targets.length() % 2 == 1 && mask;
    if (!valid) { autoReply("@AUTO:ERR:SLEEP_FORMAT"); return true; }
    uint32_t date; uint8_t hh, mm;
    if (!readAutoTime(date, hh, mm)) {
      autoReply("@AUTO:ERR:CLOCK_INVALID"); return true;
    }
    if (saveAutoSettings(true, hour, minute, mask, rainAutoEnabled)) {
      // 예약을 다시 저장해도 오늘 실행한 기록은 유지한다.
      sleepPendingMask = 0;
      autoReply("@AUTO:ACK:SLEEP:ON");
      sendAutoState();
    }
    return true;
  }
  autoReply("@AUTO:ERR:COMMAND");
  return true;
}


// 창문 닫힘을 B의 출력 상태로 확인한다. 현관문은 빗물 자동 닫기 대상에서 뺀다.
// 미확인 창문은 1초마다 닫기를 다시 요청한다. SERVO4는 상태 형식에 남아 있는 자리다.
bool closeRainWindows() {
  static unsigned long lastSend=0;
  static bool announced=false;
  if(!rainAutoEnabled || !rainDetected) {announced=false;return true;}
  if(!boardFresh()) return false;
  bool need=false;
  for(int i=1;i<4;i++) if(!remoteValid[6+i] || remoteState[6+i]) need=true;
  if(!need) {announced=false;return true;}
  if(millis()-lastSend<1000) return false;
  lastSend=millis();
  for(int i=1;i<4;i++) {
    if(!remoteValid[6+i] || remoteState[6+i]) BoardLink.println("SERVO"+String(i+1)+":CLOSE");
  }
  // 닫기 요청을 반복해도 앱 알림은 첫 요청 때 한 번만 보낸다.
  if(!announced) {
    lastAutoEvent="RAIN:CLOSE_SENT";
    autoReply("@AUTO:EVENT:"+lastAutoEvent);
    announced=true;
  }
  return false;
}


// 예약 대상에서 OFF 응답이 확인된 조명을 하나씩 뺀다.
// 15초 안에 모두 확인되면 완료 이벤트를 보낸다. 시간이 지나면 타임아웃을 알린다.
void updateSleepDelivery() {
  if (!sleepPendingMask) return;
  if (millis() - sleepPendingSince > 15000) {
    sleepPendingMask = 0;
    lastAutoEvent = "SLEEP:DELIVERY_TIMEOUT";
    autoReply("@AUTO:EVENT:" + lastAutoEvent);
    return;
  }
  if (!boardFresh()) return;
  if (millis() - lastSleepRetry < 1000) return;
  lastSleepRetry = millis();
  for (int i = 0; i < 5; i++) {
    if (!(sleepPendingMask & (1u << i))) continue;
    if (!remoteState[i]) sleepPendingMask &= ~(1u << i);
    else BoardLink.println("LED" + String(i + 1) + ":OFF");
  }
  if (!sleepPendingMask) {
    lastAutoEvent = "SLEEP:OUTPUT_OFF_CONFIRMED";
    autoReply("@AUTO:EVENT:" + lastAutoEvent);
  }
}


// DHT22 값이 유효하고 B의 출력 상태가 최신일 때만 습도에 따라 팬을 제어한다.
// 같은 팬 명령은 1초에 한 번까지만 보낸다.
void updateFanAutomation() {
  const String output = remoteText(5);
  if (output != lastFanAutoOutput) sendFanAutoState();
  if (!fanAutoEnabled) return;
  if (!sensorValid || humidity < 0.0f || humidity > 100.0f || output == "UNKNOWN") return;

  const bool shouldRun = humidity >= FAN_HUMIDITY_THRESHOLD;
  if (remoteState[5] == shouldRun) return;

  static bool sent = false;
  static bool lastTarget = false;
  static unsigned long lastSentAt = 0;
  const unsigned long now = millis();
  if (sent && lastTarget == shouldRun && now - lastSentAt < 1000) return;

  BoardLink.println(shouldRun ? "FAN1:ON" : "FAN1:OFF");
  sent = true;
  lastTarget = shouldRun;
  lastSentAt = now;
}

// 빗물 자동 닫기, 습도 팬 제어, 예약 조명 끄기를 매 루프에서 확인한다.
void updateAutomation() {
  checkAutoSession();
  updateAutoStop();
  updateFanAutomation();
  if (rainSampleKnown) closeRainWindows();
  updateSleepDelivery();
  if (!sleepEnabled) return;
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck < 250) return;
  lastCheck = millis();
  uint32_t date; uint8_t hour, minute;
  if (!readAutoTime(date, hour, minute)) return;
  // 예약은 지정한 1분 동안만 시작하고, 같은 날 한 번만 실행한다.
  if (hour != sleepHour || minute != sleepMinute || date <= lastSleepDate) return;
  if (!boardFresh()) return;
  // 실행 날짜를 명령보다 먼저 저장한다. 재부팅해도 수동으로 다시 켠 조명이 예약 때문에 또 꺼지지 않게 한다.
  if (!autoStorageReady || autoPrefs.putUInt("sleepDate", date) != sizeof(uint32_t)) {
    static bool reported = false;
    if (!reported) autoReply("@AUTO:ERR:SLEEP_DATE_STORAGE");
    reported = true;
    return;
  }
  lastSleepDate = date;
  sleepPendingMask = sleepMask;
  sleepPendingSince = millis();
  // 첫 OFF 요청은 1초를 더 기다리지 않고 바로 보낸다.
  lastSleepRetry = millis() - 1000;
  lastAutoEvent = "SLEEP:STARTED";
  autoReply("@AUTO:EVENT:" + lastAutoEvent);
  updateSleepDelivery();
}

// 정전식 터치와 TFT 탭
const int TOUCH_SDA=21, TOUCH_SCL=22, TOUCH_RST=16, TOUCH_INT=17;
const uint8_t TOUCH_ADDR=0x38;
// 모서리 테스트로 맞춘 가로 화면 좌표: x=rawY, y=319-rawX.
const bool TOUCH_SWAP_XY = true;
const bool TOUCH_FLIP_X  = false;
const bool TOUCH_FLIP_Y  = true;
const bool TOUCH_DEBUG=true;
// 손을 뗄 때까지 같은 터치를 한 번만 처리한다.
bool touchReady=false, touchHeld=false;
uint8_t activeTab=0;
String uiNotice="Ready";
unsigned long noticeUntil=0;
String lastFrame="";
String lastPaintedClock="";
int paintedTab=-1;
unsigned long lastUiPaint=0, lastTouchPoll=0;


bool touchRead(uint8_t reg, uint8_t *dst, uint8_t count) {
  Wire.beginTransmission(TOUCH_ADDR); Wire.write(reg);
  // 레지스터 주소를 보낸 뒤 STOP 없이 읽기로 이어 간다.
  if(Wire.endTransmission(false)!=0) return false;
  if(Wire.requestFrom(TOUCH_ADDR,count)!=count) return false;
  for(int i=0;i<count;i++) dst[i]=Wire.read();
  return true;
}

// FT5336 ID와 실물에서 확인한 FocalTech A8=11/A3=64 조합을 허용한다.
void setupTouch() {
  pinMode(TOUCH_RST,OUTPUT); digitalWrite(TOUCH_RST,LOW); delay(20);
  digitalWrite(TOUCH_RST,HIGH); delay(200);
  pinMode(TOUCH_INT,INPUT); // 좌표를 주기적으로 읽으므로 INT는 입력으로만 둔다.
  Wire.begin(TOUCH_SDA,TOUCH_SCL); Wire.setClock(100000); Wire.setTimeOut(20);
  uint8_t id=0,cipher=0;
  bool ok=touchRead(0xA8,&id,1);
  touchRead(0xA3,&cipher,1); // A3 값은 칩 식별 보조와 진단 로그에 쓴다.
  touchReady=ok && (id==0x51 || (id==0x11 && cipher==0x64));
  if(touchReady) {
    Wire.beginTransmission(TOUCH_ADDR);
    Wire.write(0xA4); Wire.write(0x00); // G_MODE를 폴링으로 설정한다.
    touchReady=Wire.endTransmission()==0;
  }
  Serial.printf("FocalTech 0x38: %s, ID[A8]=0x%02X cipher[A3]=0x%02X\n",touchReady?"READY":"UNVERIFIED / NOT FOUND",id,cipher);
  if(!touchReady) {
    Serial.println("Touch disabled. Check I2C wiring/controller; do not guess another driver.");
    Serial.print("I2C addresses:");
    for(int a=1;a<127;a++) {Wire.beginTransmission(a);if(Wire.endTransmission()==0) Serial.printf(" 0x%02X",a);}
    Serial.println();
  }
  tft.fillScreen(TFT_BLACK); lastFrame="";
}

// 화면 안내 문구는 4초 동안 표시한다.
void uiMessage(const String &msg) {uiNotice=msg;noticeUntil=millis()+4000;lastFrame="";}

// 긴 글자가 짧은 글자로 바뀔 때 잔상이 남지 않도록 배경도 덮는다.
void uiText(const String &s,int x,int y,uint16_t color=TFT_WHITE,int font=2) {
  tft.setTextDatum(TL_DATUM);tft.setTextColor(color,TFT_BLACK);
  int padding=(y>=65 && y<=183 && x<230)?225:480-x;
  tft.setTextPadding(padding);
  tft.drawString(s,x,y,font);
  tft.setTextPadding(0);
}

// 버튼 위치나 크기를 바꾸면 onTouch()의 판정 범위도 같이 맞춘다.
void uiButton(int x,int y,int w,int h,const String &s,uint16_t color) {
  tft.fillRoundRect(x,y,w,h,5,color);
  tft.setTextDatum(MC_DATUM);tft.setTextColor(TFT_WHITE,color);
  tft.drawString(s,x+w/2,y+h/2,2);
}

String uiClock() {
  if(!rtc.IsDateTimeValid()) return "RTC INVALID";
  RtcDateTime n=rtc.GetDateTime();char b[24];
  snprintf(b,sizeof(b),"%04u-%02u-%02u %02u:%02u:%02u",n.Year(),n.Month(),n.Day(),n.Hour(),n.Minute(),n.Second());
  return String(b);
}

// 이전에 그린 내용과 비교할 문자열. 시계는 따로 갱신한다.
String uiSignature(const String &clock) {
  String s=String(activeTab)+String(WiFi.status())+String(SerialBT.hasClient())+String(boardFresh())+String(touchReady);
  s+=String(sensorValid)+String(temperature,1)+String(humidity,1)+String(lightValue)+String(rainDetected)+String(intrusionDetected);
  for(int i=0;i<10;i++) s+=String(remoteState[i])+String(remoteValid[i]);
  s+=String(sleepEnabled)+String(sleepHour)+String(sleepMinute)+String(rainAutoEnabled)+lastAutoEvent;
  if(noticeUntil && (long)(noticeUntil-millis())>0) s+=uiNotice;
  return s;
}

// 탭 순서: 상태, 조명, 문·창문, 팬.
void paintUI(const String &clock) {
  // 탭을 바꿀 때만 본문을 지워 화면 깜빡임을 줄인다.
  if(paintedTab!=activeTab) {
    tft.fillRect(0,54,480,266,TFT_BLACK);
    paintedTab=activeTab;
  }
  uiText("AI SMART HOME",10,5,TFT_CYAN);
  uiText(clock,235,5,TFT_WHITE);
  uiText(String("WiFi:")+(WiFi.status()==WL_CONNECTED?"OK":"OFF")+"  BT:"+(SerialBT.hasClient()?"OK":"OFF")+"  B:"+(boardFresh()?"OK":"STALE")+"  Touch:"+(touchReady?"OK":"CHECK"),10,29,TFT_LIGHTGREY);
  tft.drawFastHLine(0,52,480,TFT_DARKGREY);
  if(activeTab==0) {
    uiText("Temperature",12,65,TFT_ORANGE); uiText(sensorValid?String(temperature,1)+" C":"UNKNOWN",12,87,TFT_WHITE,4);
    uiText("Humidity",250,65,TFT_CYAN); uiText(sensorValid?String(humidity,1)+" %":"UNKNOWN",250,87,TFT_WHITE,4);
    uiText("Light: "+String(lightValue),12,125);
    uiText(String("Rain: ")+(!rainSampleKnown?"UNKNOWN":rainDetected?"DETECTED":"DRY"),250,125,rainDetected?TFT_YELLOW:TFT_WHITE);
    uiText(String("Intrusion: ")+(intrusionDetected?"DETECTED":"CLEAR"),12,154,intrusionDetected?TFT_RED:TFT_GREEN);
    uiText("Front door: "+servoText(0),250,154);
    char tm[8];snprintf(tm,sizeof(tm),"%02u:%02u",sleepHour,sleepMinute);
    uiText(String("Sleep timer: ")+(sleepEnabled?String(tm):"OFF"),12,183);
    uiText(String("Rain auto: ")+(rainAutoEnabled?"ON":"OFF"),250,183);
    uiText("Last: "+lastAutoEvent,12,216,TFT_LIGHTGREY);
  } else if(activeTab==1) {
    const char* const lightNames[5] = {
  "Entry", "Living Room", "Room", "Hallway", "Bathroom"
  };
    for(int i=0;i<5;i++) {
      int y=60+i*36;
      uiText(lightNames[i], 12, y + 7);
      uiText(remoteText(i),125,y+7,boardFresh()&&remoteState[i]?TFT_GREEN:TFT_LIGHTGREY);
      uiButton(270,y,85,30,"ON",boardFresh()?TFT_DARKGREEN:TFT_DARKGREY);
      uiButton(365,y,100,30,"OFF",boardFresh()?TFT_MAROON:TFT_DARKGREY);
    }
  } else if(activeTab==2) {
    for(int i=0;i<3;i++) {
      int y=62+i*43;
      uiText(i==0?"FRONT DOOR":"WINDOW "+String(i),10,y+9);
      uiText(servoText(i),140,y+9,TFT_LIGHTGREY);
      bool locked=i>0 && rainAutoEnabled && rainDetected;
      uiButton(270,y,90,34,locked?"LOCKED":"OPEN",boardFresh()&&!locked?TFT_DARKGREEN:TFT_DARKGREY);
      uiButton(370,y,100,34,"CLOSE",boardFresh()?TFT_MAROON:TFT_DARKGREY);
    }
    uiText("Status = B output setting; no position sensor",10,240,TFT_LIGHTGREY);
  } else {
    uiText("COOLING FAN",20,75,TFT_CYAN,4);
    const String fanStatus = remoteText(5);
    const bool canControl = fanStatus != "UNKNOWN";
    uiText("Fan output: " + fanStatus,20,120,canControl?TFT_GREEN:TFT_YELLOW);
    uiButton(65,165,150,50,"ON",canControl?TFT_DARKGREEN:TFT_DARKGREY);
    uiButton(265,165,150,50,"OFF",canControl?TFT_MAROON:TFT_DARKGREY);
    uiText(canControl?"State reported by Board B":"Waiting for Board B fan status",20,235,TFT_LIGHTGREY);
  }
  uiText(noticeUntil && (long)(noticeUntil-millis())>0?uiNotice:String(""),10,256,TFT_YELLOW);
  const char *tabs[4]={"STATUS","LIGHTS","DOORS","FAN"};
  for(int i=0;i<4;i++) uiButton(i*120+2,280,116,38,tabs[i],i==activeTab?TFT_BLUE:TFT_DARKGREY);
}

// 하단 탭부터 확인하고, 장치 버튼은 앱과 같은 명령 처리 함수를 쓴다.
void onTouch(int x,int y) {
  if(y>=280 && y<320) {activeTab=constrain(x/120,0,3);lastFrame="";return;}
  if (activeTab == 3) {
    if (y < 165 || y >= 215) return;
    const bool on = x >= 65 && x < 215;
    const bool off = x >= 265 && x < 415;
    if (!on && !off) return;
    if (remoteText(5) == "UNKNOWN") {
      uiMessage("Board B fan status unavailable");
      return;
    }
    if (fanAutoEnabled) {
      uiMessage("Humidity auto active - disable in app");
      return;
    }
    handleCommand(on ? "FAN1:ON" : "FAN1:OFF");
    uiMessage("Command sent - waiting for B");
    return;
  }
  if(activeTab!=1 && activeTab!=2) return;
  if(!boardFresh()) {uiMessage("Board B unavailable");return;}
  if(activeTab==1) {
    for(int i=0;i<5;i++) {
      // 문·창문 버튼의 간격과 높이는 그리는 쪽과 같아야 한다.
      int top=60+i*36;if(y<top || y>=top+30) continue;
      if(x>=270 && x<355) {
        if (sleepLightLocked(i)) {uiMessage("Sleep timer: ON blocked this minute");return;}
        handleCommand("LED"+String(i+1)+":ON");uiMessage("Command sent - waiting for B");
      }
      else if(x>=365 && x<465) {handleCommand("LED"+String(i+1)+":OFF");uiMessage("Command sent - waiting for B");}
    }
  } else {
    for(int i=0;i<3;i++) {
      int top=62+i*43;if(y<top || y>=top+34) continue;
      if(x>=270 && x<360) {
        if(i>0 && rainAutoEnabled && rainDetected) {uiMessage("Rain lock: opening blocked");return;}
        handleCommand("SERVO"+String(i+1)+":OPEN");uiMessage("Open requested; check B state");
      } else if(x>=370 && x<470) {handleCommand("SERVO"+String(i+1)+":CLOSE");uiMessage("Close requested; check B state");}
    }
  }
}

// 터치는 25ms, 화면 변경은 200ms 간격으로 확인한다.
// 진단 로그의 points는 그 순간의 접촉 수다.
// 시각만 달라지면 시계 부분만 다시 그린다.
void updateTouchUI() {
  static unsigned long lastTouchDiag=0;
  if(millis()-lastTouchDiag>=5000) {
    lastTouchDiag=millis();uint8_t id=0,cipher=0,points=0;
    bool busOK=touchRead(0xA8,&id,1);
    touchRead(0xA3,&cipher,1);touchRead(0x02,&points,1);
    Serial.printf("TOUCH_DIAG ready=%d I2C38=%s A8=%02X A3=%02X points=%u SDA=21 SCL=22 RST=16 INT=17\n",
      touchReady,busOK?"OK":"FAIL",id,cipher,points&0x0F);
  }
  if(touchReady && millis()-lastTouchPoll>=25) {
    lastTouchPoll=millis();uint8_t p[5];
    if(touchRead(0x02,p,5)) {
      uint8_t n=p[0]&0x0F;
      if(n==0 || ((p[1]>>6)&3)==1) touchHeld=false;
      else if(n==1 && !touchHeld) {
        // 좌표는 상위 4비트와 하위 8비트를 이어 붙인다.
        int x=((p[1]&0x0F)<<8)|p[2], y=((p[3]&0x0F)<<8)|p[4];
        int rawX=x,rawY=y;
        // 가로 화면에 맞게 X와 Y를 바꾼 뒤 필요한 축을 반전한다.
        if(TOUCH_SWAP_XY) {int z=x;x=y;y=z;}
        if(TOUCH_FLIP_X) x=479-x;
        if(TOUCH_FLIP_Y) y=319-y;
        if(TOUCH_DEBUG) Serial.printf("Touch raw=%d,%d screen=%d,%d\n",rawX,rawY,x,y);
        touchHeld=true;
        if(x>=0 && x<480 && y>=0 && y<320) onTouch(x,y);
      }
    }
  }
  if(millis()-lastUiPaint<200) return;
  lastUiPaint=millis();String clock=uiClock(),sig=uiSignature(clock);
  if(sig!=lastFrame) {lastFrame=sig;paintUI(clock);lastPaintedClock=clock;}
  else if(clock!=lastPaintedClock) {uiText(clock,235,5,TFT_WHITE);lastPaintedClock=clock;}
}
