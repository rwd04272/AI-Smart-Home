/*
 * AI Smart Home · 보드 B (ESP32-WROOM-32)
 * A나 USB 시리얼에서 명령을 받아 조명, 서보, 팬, 부저를 제어한다.
 * ACK는 명령 적용 응답이고, STATE2는 마지막 출력 설정을 보낸다.
 *
 * WS2812B 12구 링 1~5 DI: GPIO 13 / 14 / 27 / 32 / 33
 * 서보 1~3: GPIO 16(현관문) / 17(창문 1) / 21(창문 2)
 * 팬 릴레이: GPIO 18 / 부저: GPIO 19
 * UART: B RX26 ← A TX25, B TX25 → A RX26.
 * LED 링과 서보는 외부 5V를 쓰고, 외부 전원과 두 보드의 GND를 공유한다.
 */
#include <Arduino.h>
#include <ESP32Servo.h>
#include <esp_timer.h>
#include <Adafruit_NeoPixel.h>

// 보드 A와는 UART2, PC 시리얼 모니터와는 USB로 통신한다.
HardwareSerial BoardLink(2);
// 조명 1~5 순서: 현관, 거실, 방, 복도, 화장실.
const int LED_PINS[5]={13,14,27,32,33};

// 조명마다 링 하나의 DI를 연결한다.
constexpr uint16_t RING_PIXELS = 12;
constexpr uint8_t RING_BRIGHTNESS = 64; // 전체 링 공통 밝기. 64는 최대값 255의 약 25%.
// 기본 점등 색은 흰색.
constexpr uint8_t LIGHT_R = 255, LIGHT_G = 255, LIGHT_B = 255;
Adafruit_NeoPixel lightRings[5] = {
  Adafruit_NeoPixel(RING_PIXELS, LED_PINS[0], NEO_GRB + NEO_KHZ800),
  Adafruit_NeoPixel(RING_PIXELS, LED_PINS[1], NEO_GRB + NEO_KHZ800),
  Adafruit_NeoPixel(RING_PIXELS, LED_PINS[2], NEO_GRB + NEO_KHZ800),
  Adafruit_NeoPixel(RING_PIXELS, LED_PINS[3], NEO_GRB + NEO_KHZ800),
  Adafruit_NeoPixel(RING_PIXELS, LED_PINS[4], NEO_GRB + NEO_KHZ800)
};
const int SERVO_PINS[3]={16,17,21};

// 닫힘은 0도, 열림은 90도. 장착 방향에 맞춰 서보별로 조절할 수 있다.
const int SERVO_CLOSED[3]={0,0,0};
const int SERVO_OPEN[3]={90,90,90};
const int FAN_PIN=18, BUZZER_PIN=19, BUZZER_FREQ=500;

// GPIO는 팬 릴레이 입력 신호에 사용한다.
const bool FAN_ENABLED = true;
// LOW 트리거 릴레이를 쓰면 FAN_ON_LEVEL을 LOW로 바꾼다.
const int FAN_ON_LEVEL = HIGH;
const int FAN_OFF_LEVEL = FAN_ON_LEVEL == HIGH ? LOW : HIGH;
Servo servos[3];
// CLOSE나 숫자 각도 명령 후 1.5초가 지나면 PWM을 끊고 2초간 쉰다.
constexpr unsigned long SERVO_DETACH_DELAY_MS = 1500;
constexpr unsigned long SERVO_REST_MS = 2000;
bool servoDetachPending[3] = {};
bool servoResting[3] = {};
unsigned long servoStartedAt[3] = {};
unsigned long servoStoppedAt[3] = {};
int servoLastAngle[3] = {-1,-1,-1};

// detach()는 제어 신호만 끊는다. 서보에 연결된 외부 5V는 계속 들어온다.
void updateServos() {
  const unsigned long now = millis();
  for (int i=0; i<3; i++) {
    if (servoDetachPending[i] && now-servoStartedAt[i]>=SERVO_DETACH_DELAY_MS) {
      servos[i].detach();
      servoDetachPending[i]=false;
      servoResting[i]=true;
      servoStoppedAt[i]=now;
      Serial.printf("Servo %d detached after %lu ms\n", i+1, now-servoStartedAt[i]);
    }
    if (servoResting[i] && now-servoStoppedAt[i]>=SERVO_REST_MS)
      servoResting[i]=false;
  }
}

// 부저는 서보의 PWM 타이머와 겹치지 않도록 esp_timer를 쓴다.
esp_timer_handle_t buzzerTimer = nullptr;
void buzzerTick(void *) {
  digitalWrite(BUZZER_PIN, !digitalRead(BUZZER_PIN));
}

// state[0~4]는 조명, state[5]는 팬의 출력 상태.
bool state[6]={};

bool partyActive[5] = {};
constexpr unsigned long PARTY_INTERVAL_MS = 300;
unsigned long lastPartyFrameAt = 0;
uint8_t partyPhase = 0;

// 단색이나 소등을 적용할 때는 파티 효과도 종료한다.
void setLightColor(uint8_t index, uint32_t color) {
  partyActive[index] = false;
  lightRings[index].fill(color);
  lightRings[index].show();
  state[index] = color != 0;
}

void setLight(uint8_t index, bool on) {
  if (index >= 5) return;

  const uint32_t white = Adafruit_NeoPixel::Color(LIGHT_R, LIGHT_G, LIGHT_B);
  setLightColor(index, on ? white : 0);
}

void drawPartyFrame(uint8_t index) {
  const uint32_t colors[] = {
    Adafruit_NeoPixel::Color(255, 0, 100),  // 분홍
    Adafruit_NeoPixel::Color(0, 80, 255),   // 파랑
    Adafruit_NeoPixel::Color(140, 0, 255)   // 보라
  };

  for (uint16_t pixel = 0; pixel < RING_PIXELS; pixel++) {
    // 프레임마다 색 배치를 한 칸씩 옮겨 빛이 돌게 한다.
    lightRings[index].setPixelColor(pixel, colors[(pixel + partyPhase) % 3]);
  }
  lightRings[index].show();
}

void setLightScene(uint8_t index, const String &scene) {
  if (scene == "NORMAL") {
    setLight(index, true);
  } else if (scene == "RELAX") {
    setLightColor(index, Adafruit_NeoPixel::Color(120, 45, 8));
  } else if (scene == "MOVIE") {
    setLightColor(index, Adafruit_NeoPixel::Color(0, 0, 40));
  } else if (scene == "CHRISTMAS") {
    partyActive[index] = false;
    const uint32_t red = Adafruit_NeoPixel::Color(255, 0, 0);
    const uint32_t green = Adafruit_NeoPixel::Color(0, 255, 0);

    for (uint16_t pixel = 0; pixel < RING_PIXELS; pixel++) {
      // 크리스마스 효과는 빨강과 초록을 번갈아 배치한다.
      lightRings[index].setPixelColor(pixel, pixel % 2 == 0 ? red : green);
    }
    lightRings[index].show();
    state[index] = true;
  } else if (scene == "PARTY") {
    partyActive[index] = true;
    state[index] = true;
    // 첫 파티 프레임은 바로 그린다.
    drawPartyFrame(index);
  }
}

// 파티 효과가 켜진 링만 300ms마다 다시 그린다.
void updatePartyLights() {
  const unsigned long now = millis();
  if (now - lastPartyFrameAt < PARTY_INTERVAL_MS) return;

  lastPartyFrameAt = now;
  partyPhase = (partyPhase + 1) % 3;

  for (uint8_t i = 0; i < 5; i++) {
    if (partyActive[i]) drawPartyFrame(i);
  }
}



// 서보 상태 값: -1은 UNKNOWN, 0은 닫힘, 1은 열림.
int8_t servoState[3]={0,0,0};
bool alarmOn=false,alarmReceived=false;
unsigned long lastAlarmReceived=0,lastStateSent=0;

// UART와 USB는 버퍼를 따로 둔다. 한 번에 덜 들어온 명령은 줄바꿈까지 기다린다.
String linkBuf,usbBuf;
bool linkOverflow=false,usbOverflow=false;


// 경보 중에만 타이머로 부저를 500Hz 구동한다.
void setAlarm(bool on) {
  if (on == alarmOn) return;
  if (!buzzerTimer) return;
  if (on) {
    if (esp_timer_start_periodic(buzzerTimer, 1000000UL / (2 * BUZZER_FREQ)) != ESP_OK) return;
  } else {
    esp_timer_stop(buzzerTimer);
    digitalWrite(BUZZER_PIN, LOW);
  }
  alarmOn = on;
}

// STATE2는 조명 5개, 팬, 서보 3개, 호환용 CLOSED 순서로 보낸다.
void sendState() {
  String msg="STATE2:";
  for(int i=0;i<6;i++) {
    if(i) msg+=',';
    msg+=(i==5 && !FAN_ENABLED)?"UNKNOWN":state[i]?"ON":"OFF";
  }
  for(int i=0;i<3;i++) {
    msg+=',';
    // PWM을 끊은 뒤에도 마지막 명령 상태를 보낸다. 숫자 각도는 UNKNOWN이다.
    msg+=servoState[i]<0 ? "UNKNOWN" : servoState[i]?"OPEN":"CLOSED";
  }
  msg+=",CLOSED"; // 기존 앱과 상태 항목 수를 맞추기 위한 자리.
  BoardLink.println(msg);Serial.println(msg);lastStateSent=millis();
}

void reply(const String &s) {BoardLink.println(s);Serial.println(s);}

// RGB는 쉼표로 구분한 0~255 정수 세 개를 받는다.
bool parseRgb(const String &text, uint8_t (&rgb)[3]) {
  int start = 0;
  const int length = text.length();

  for (int channel = 0; channel < 3; channel++) {
    const int end = channel < 2 ? text.indexOf(',', start) : length;
    if (end < 0 || end == start) return false;

    String part = text.substring(start, end);
    part.trim();
    if (part.length() == 0 || part.length() > 3) return false;

    int value = 0;
    for (unsigned int i = 0; i < part.length(); i++) {
      const char digit = part[i];
      if (digit < '0' || digit > '9') return false;
      value = value * 10 + (digit - '0');
    }

    if (value > 255) return false;
    rgb[channel] = static_cast<uint8_t>(value);
    start = end + 1;
  }

  return true;
}

// ALARM과 GET:STATE를 먼저 처리하고, 나머지는 장치명과 값으로 나눈다.
void handleCommand(String cmd) {
  cmd.trim();cmd.toUpperCase();
  // 같은 경보가 반복되어도 마지막 수신 시각은 갱신한다.
  if(cmd=="ALARM:ON" || cmd=="ALARM:OFF") {
    lastAlarmReceived=millis();alarmReceived=true;setAlarm(cmd=="ALARM:ON");return;
  }
  // 상태 요청이 오면 1초 주기를 기다리지 않고 바로 보낸다.
  if(cmd=="GET:STATE") {sendState();return;}
  // 첫 콜론에서만 나눈다. RGB와 SCENE에 쓰이는 뒤쪽 콜론은 값에 남긴다.
  int sep=cmd.indexOf(':');
  if(sep<0) {reply("ERR:FORMAT");return;}
  String dev=cmd.substring(0,sep),val=cmd.substring(sep+1);val.trim();
  if(dev=="SERVO4") {reply("ERR:SERVO_UNAVAILABLE:SERVO4");return;}
  if(dev.startsWith("SERVO") && dev.length()==6 && dev[5]>='1' && dev[5]<='3') {
    int i=dev[5]-'1';
    int angle=-1;
    int8_t nextState=-1;
    if(val=="OPEN") {angle=SERVO_OPEN[i];nextState=1;}
    else if(val=="CLOSE") {angle=SERVO_CLOSED[i];nextState=0;}
    else {
      bool numeric=val.length()>0 && val.length()<=3;
      for(unsigned int j=0;j<val.length();j++) if(!isDigit(val[j])) numeric=false;
      if(!numeric || val.toInt()>180) {reply("ERR:SERVO_VALUE");return;}
      angle=val.toInt();
    }
    updateServos();
    // 같은 명령을 다시 받으면 응답만 보낸다. PWM 유지나 대기 시간을 늘리지 않는다.
    if((servos[i].attached() || servoResting[i]) &&
       servoLastAngle[i]==angle && servoState[i]==nextState) {
      reply("ACK:"+dev+":"+val);sendState();return;
    }
    // 이동 후 PWM을 끊기까지의 대기 시간과 휴식 시간에는 새 구동 명령을 받지 않는다.
    if(servoDetachPending[i] || servoResting[i]) {
      reply("ERR:SERVO_BUSY:"+dev);sendState();return;
    }
    if(!servos[i].attached()) servos[i].attach(SERVO_PINS[i],500,2400);
    if(!servos[i].attached()) {
      servoLastAngle[i]=-1;
      reply("ERR:SERVO_UNAVAILABLE:"+dev);sendState();return;
    }
    Serial.printf("Servo %d target=%d\n", i+1, angle);
    servoStartedAt[i]=millis();
    servoDetachPending[i]=(val!="OPEN"); // OPEN 상태에서 각도가 풀리지 않도록 PWM을 유지한다.
    servos[i].write(angle);
    servoLastAngle[i]=angle;
    servoState[i]=nextState;
    reply("ACK:"+dev+":"+val);sendState();return;
  }

  const bool isSingleLight =
      dev.length() == 4 && dev.startsWith("LED") &&
      dev[3] >= '1' && dev[3] <= '5';
  const bool isAllLights = dev == "LEDALL";

  if ((isSingleLight || isAllLights) &&
      (val.startsWith("RGB:") || val.startsWith("SCENE:"))) {
    // LED1~5는 링 하나, LEDALL은 링 다섯 개에 적용한다.
    const int first = isAllLights ? 0 : dev[3] - '1';
    const int end = isAllLights ? 5 : first + 1;

    if (val.startsWith("RGB:")) {
      uint8_t rgb[3];
      if (!parseRgb(val.substring(4), rgb)) {
        reply("ERR:RGB_VALUE");
        return;
      }

      const uint32_t color = Adafruit_NeoPixel::Color(rgb[0], rgb[1], rgb[2]);
      for (int i = first; i < end; i++) {
        setLightColor(i, color);
      }
    } else {
      String scene = val.substring(6);
      scene.trim();
      if (scene != "CHRISTMAS" && scene != "PARTY" &&
          scene != "RELAX" && scene != "MOVIE" && scene != "NORMAL") {
        reply("ERR:LED_SCENE");
        return;
      }

      for (int i = first; i < end; i++) {
        setLightScene(i, scene);
      }
    }

    reply("ACK:" + dev + ":" + val);
    sendState();
    return;
  }
  
  if(val!="ON" && val!="OFF") {reply("ERR:VALUE");return;}
  bool on=val=="ON";
  if(dev.length()==4 && dev.startsWith("LED") && dev[3]>='1' && dev[3]<='5') {
    int i=dev[3]-'1';setLight(i,on);
  } else if(dev=="FAN1") {
    if(!FAN_ENABLED) {reply("ERR:FAN_DISABLED");sendState();return;}
    digitalWrite(FAN_PIN,on?FAN_ON_LEVEL:FAN_OFF_LEVEL);state[5]=on;
  } else {reply("ERR:DEVICE");return;}
  reply("ACK:"+dev+":"+val);sendState();
}

// UART와 USB가 같은 수신 함수를 쓴다. LF에서 처리하고 CR은 건너뛴다.
void readCommands(Stream &port,String &buf,bool &overflow) {
  while(port.available()) {
    updateServos();
    updateServos();
    char c=(char)port.read();
    if(c=='\n') {if(!overflow && buf.length()) { Serial.print(&port == &Serial ? "RX USB: " : "RX UART: "); Serial.println(buf); handleCommand(buf); }buf="";overflow=false;}
    else if(c!='\r' && !overflow) {
      // 96자를 넘긴 줄은 끝까지 버려 뒷부분이 독립 명령으로 처리되는 걸 막는다.
      if(buf.length()<96) buf+=c;else {buf="";overflow=true;}
    }
  }
}

// 전원을 켜면 조명·팬·부저를 끄고, 서보 PWM은 첫 명령이 올 때 연결한다.
void setup() {
  Serial.begin(115200);BoardLink.begin(115200,SERIAL_8N1,26,25);
  digitalWrite(BUZZER_PIN,LOW);pinMode(BUZZER_PIN,OUTPUT);
  for(int i=0;i<5;i++) {
    lightRings[i].begin();
    lightRings[i].setBrightness(RING_BRIGHTNESS);
    setLight(i,false);
  }
  if(FAN_ENABLED) {digitalWrite(FAN_PIN,FAN_OFF_LEVEL);pinMode(FAN_PIN,OUTPUT);}
  for(int i=0;i<3;i++) {
    servos[i].setPeriodHertz(50);
  }
  // 부저 타이머를 만들어 두고 경보가 올 때 시작한다.
  esp_timer_create_args_t args = {};
  args.callback = buzzerTick;
  args.name = "buzzer";
  if (esp_timer_create(&args, &buzzerTimer) != ESP_OK) {
    buzzerTimer = nullptr;
    Serial.println("Buzzer timer create failed");
  }
  Serial.println("Board B ready. STATE2 + RGB/SCENE.");sendState();
}

void loop() {
  updateServos();
  readCommands(BoardLink,linkBuf,linkOverflow);readCommands(Serial,usbBuf,usbOverflow);
  updateServos();
  updatePartyLights();
  // 변화가 없어도 1초마다 같은 STATE2를 보낸다.
  if(millis()-lastStateSent>=1000) sendState();
  // 경보 메시지가 3초 넘게 끊기면 부저를 끈다.
  if(alarmReceived && millis()-lastAlarmReceived>3000) {setAlarm(false);alarmReceived=false;}
  delay(1);
}
