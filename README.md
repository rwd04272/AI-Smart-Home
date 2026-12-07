# 🏠 AI Smart Home — 자연어로 제어하는 스마트홈

> ESP32 두 대와 MIT App Inventor, Google Gemini API로 만든 **대화형 스마트홈 모형**입니다.
> "거실불 보라색으로", "방불은 크리스마스 분위기로"처럼 말하면 AI가 현재 센서 상태를 보고 판단해 조명·창문·팬을 제어합니다.

캡스톤디자인 · AI 프로젝트 과목 (2026년 2학기)

| 완성 모형 | AI 채팅으로 조명 제어 | 링마다 다른 색·효과 |
|:---:|:---:|:---:|
| <img src="docs/images/model_front.jpg" width="260"> | <img src="docs/images/demo_chat.jpg" width="150"> | <img src="docs/images/demo_lights.jpg" width="210"> |


---

## 📌 주요 기능

| 모드 | 기능 |
|---|---|
| **AI 모드** | Gemini 기반 한국어 채팅·음성 입력, 공간 이름("거실불", "화장실불")으로 조명 지정, RGB 색상·분위기 효과(크리스마스·파티·휴식·영화), 창문·팬 제어, 상황에 맞는 제안 → 동의 후 실행, 대화 기록 저장·복원 |
| **자동 모드** | 습도 70% 이상 팬 자동 ON, 지정 시각 취침 소등, 빗물 감지 시 창문 자동 닫힘 (자동모드 화면에 있는 동안만 동작) |
| **수동 모드** | 조명 5개·현관문·창문 2개·팬 버튼 제어, 실시간 환경 상태 표시 |
| **TFT 터치 UI** | 앱 없이 보드에서 직접 상태 확인·조작 (STATUS / LIGHTS / DOORS / FAN) |
| **안전장치** | AI 명령 허용 목록·형식 검사, 빗물 시 창문 열기 잠금, 침입 감지 경고등·부저, 보드 통신 끊김 시 명령 차단 |

## 🧩 시스템 구성

![architecture](docs/images/architecture.png)

| 구성 | 역할 |
|---|---|
| **스마트폰 앱** (MIT App Inventor) | 블루투스 연결, 수동·자동·AI 화면, Gemini API 호출, AI 명령 검증 |
| **보드 A** (ESP32) | 센서(DHT22·조도·빗물·IR), DS1302 RTC, ILI9488 TFT + 터치, 자동화 판단, 앱과 Bluetooth 통신 |
| **보드 B** (ESP32) | WS2812B 12구 링 ×5, SG90 서보 ×3, 팬 릴레이, 부저 출력 |
| **Gemini API** | 자연어 이해, JSON 형식 답변 생성 |

## 🤖 AI 처리 방식

![ai flow](docs/images/ai_flow.png)

1. 앱이 **최신 센서 상태 + 대화 기록**을 함께 Gemini에 보냅니다 (`responseMimeType: application/json`).
2. Gemini는 아래 JSON으로만 답합니다.
   ```json
   { "reply": "거실 조명을 보라색으로 바꿀게요.",
     "action": "execute",
     "commands": ["LED2:RGB:140,0,255"] }
   ```
3. 앱은 응답을 **두 번 디코딩**(`candidates → content → parts → text` → JSON)해 `reply`·`action`·`commands`로 나눕니다.
4. `commands`는 허용 목록·형식 검사, 연결·시간·빗물 조건을 통과해야 보드로 전송됩니다.
   - `propose` → 사용자 동의("응") 후 실행 / `execute` → 검사 후 바로 실행 / `chat` → 대화만

## 💡 조명 번호와 공간

| 명령 | LED1 | LED2 | LED3 | LED4 | LED5 |
|---|---|---|---|---|---|
| 공간 | 현관 | 거실 | 방 | 복도 | 화장실 |

## 🔧 회로도

![circuit](docs/images/circuit.png)

Fritzing 원본: [`docs/AI_Smart_Home_final.fzz`](docs/AI_Smart_Home_final.fzz) — Fritzing에서 열면 부품과 배선을 확대해 볼 수 있습니다.

## 🔌 하드웨어 핀맵

<details>
<summary><b>보드 A</b> — 판단·통신·화면</summary>

| 장치 | GPIO |
|---|---|
| DHT22 | 33 |
| CdS 조도 / 빗물 / IR | 34 / 36 / 35 |
| HW-269 경고등 | 27 |
| DS1302 RTC (DAT / CLK / CE) | 32 / 14 / 13 |
| ILI9488 TFT (MOSI / MISO / SCK / CS / DC / RST) | 23 / 19 / 18 / 15 / 2 / 4 |
| 정전식 터치 (SDA / SCL / RST / INT) | 21 / 22 / 16 / 17 |
| UART2 → 보드 B (TX / RX) | 25 / 26 |
</details>

<details>
<summary><b>보드 B</b> — 출력 실행</summary>

| 장치 | GPIO |
|---|---|
| WS2812B 링 1~5 (DI) | 13 / 14 / 27 / 32 / 33 |
| SG90 서보 1~3 (현관문 / 창문1 / 창문2) | 16 / 17 / 21 |
| 팬 릴레이 | 18 |
| 수동 부저 | 19 |
| UART2 → 보드 A (RX / TX) | 26 / 25 |
</details>

> ⚠ 링 조명·서보·팬은 **외부 5V 전원**(브레드보드마다 1개)을 사용하고, 모든 GND를 공통으로 연결합니다. 서보·링 전원을 ESP32 핀에서 직접 끌어오면 브라운아웃으로 재부팅됩니다.

## 📡 명령 프로토콜

| 명령 | 동작 |
|---|---|
| `LED1~5:ON` / `OFF` | 링 흰색 점등 / 소등 |
| `LED1~5` 또는 `LEDALL:RGB:r,g,b` | 단색 (0~255) |
| `LED1~5` 또는 `LEDALL:SCENE:이름` | `CHRISTMAS`(빨강·초록 교대), `PARTY`(분홍·파랑·보라 회전), `RELAX`, `MOVIE`, `NORMAL` |
| `SERVO1~3:OPEN` / `CLOSE` | 현관문 / 창문1 / 창문2 |
| `FAN1:ON` / `OFF` | 팬 |
| `AUTO:ENTER` / `PING` / `EXIT` | 자동모드 세션 (12초 heartbeat) |

- 보드 A → 앱: 2.5초마다 CSV 14개 항목 `온도,습도,조도,현관문,빗물,조명1~5,창문1~3,팬`
- 보드 B → 보드 A: `STATE2:` 10개 출력 상태 (1초 주기 + 명령 직후)
- 최종 모형은 창문이 2개라 서보를 3개로 줄였지만, 앱과의 호환을 위해 CSV의 창문3·STATE2의 마지막 자리는 형식만 남겨 두었습니다.

## 📁 폴더 구조

```
AI-Smart-Home/
├── firmware/
│   ├── BoardA/BoardA.ino     # 센서·TFT·자동화·Bluetooth
│   └── BoardB/BoardB.ino     # 링 조명·서보·팬·부저
├── app/AI_Smart_Home.aia     # App Inventor 프로젝트 (API 키는 비워 둠)
└── docs/
    ├── AI_Smart_Home_final.fzz   # Fritzing 회로도 원본
    └── images/               # 회로도·구성도·사진
```

## 🚀 실행 방법

### 1. 펌웨어 (Arduino IDE)
1. **보드 매니저**에서 `esp32` (Espressif) 설치 → 보드: *ESP32 Dev Module*
2. **라이브러리 매니저**에서 설치
   - 보드 A: `TFT_eSPI`, `DHT sensor library`, `Rtc by Makuna`
   - 보드 B: `ESP32Servo`, `Adafruit NeoPixel`
3. **TFT_eSPI 설정** — 라이브러리 폴더의 `User_Setup.h`를 아래처럼 수정
   ```cpp
   #define ILI9488_DRIVER
   #define TFT_MISO 19
   #define TFT_MOSI 23
   #define TFT_SCLK 18
   #define TFT_CS   15
   #define TFT_DC    2
   #define TFT_RST   4
   ```
4. `BoardA.ino`의 Wi-Fi 정보 입력 (NTP 시간 동기화용, 없어도 RTC로 동작)
   ```cpp
   const char* ssid = "YOUR_WIFI_SSID";
   const char* password = "YOUR_WIFI_PASSWORD";
   ```
5. 각 보드에 업로드 (시리얼 115200, Newline)

### 2. 앱 (MIT App Inventor)
1. 이 저장소의 `app/AI_Smart_Home.aia`를 내려받기
2. [ai2.appinventor.mit.edu](https://ai2.appinventor.mit.edu) → *Projects → Import project (.aia) from my computer*
3. **Gemini API 키 넣기** — 공개 저장소라 `.aia`의 API 키는 비워 두었습니다
   1. [Google AI Studio](https://aistudio.google.com) → *Get API key*에서 키 발급
   2. App Inventor에서 `ai_screen` 화면 → *Blocks* 열기
   3. `initialize global MyApiKey to " "` 블록의 빈 텍스트 칸에 발급받은 키 붙여넣기
   > 키를 넣은 `.aia`나 APK는 다시 공개 저장소에 올리지 마세요.
4. *Build → Android App (.apk)*로 설치 — 화면 전환 기능은 Companion보다 **APK에서 정상 동작**
5. 휴대폰에서 `AI_Smart_Home_BoardA`와 블루투스 페어링 → 앱 첫 화면 *블루투스 연결하기*에서 선택

## 🖼 완성 모형

| 앞쪽 (TFT 상태 화면) | 옆쪽 (창문·배선 정리) |
|:---:|:---:|
| <img src="docs/images/model_front.jpg" width="380"> | <img src="docs/images/model_side.jpg" width="380"> |
| **뒤쪽 (빗물 센서·창문 서보·팬)** | **외벽 "컴퓨터학부" 양각** |
| <img src="docs/images/model_back.jpg" width="380"> | <img src="docs/images/model_rear.jpg" width="380"> |

## 🛠 개발 중 해결한 주요 문제

| 문제 | 해결 |
|---|---|
| 서보 구동 시 ESP32 재부팅 | 서보 전원을 외부 5V로 분리 (브라운아웃) |
| 핀 부족·TFT 핀 충돌 | 보드 A(판단)·B(출력) 2보드 구조 + UART 상태 프로토콜 |
| 부저와 서보의 PWM 타이머 겹침 | 부저를 `esp_timer` 기반 구형파로 분리 |
| 서보 PWM 관리 | OPEN은 각도 유지를 위해 PWM 유지, CLOSE·각도 명령은 1.5초 뒤 PWM 해제 후 2초 휴식 (그동안 새 명령은 `ERR:SERVO_BUSY`) |
| AI 답변에 JSON 원문 노출 | AIRawText → AIResult → AIAnswer 변수 분리 |
| 화면 이동 시 블루투스 오류(515) | 첫 화면에서 한 번 연결·주소 저장 → 각 화면 자동 연결 |
| 자동 규칙과 수동·AI 명령 충돌 | 자동모드 화면 세션 + 12초 heartbeat로 자동 해제 |
| 외부 전원선 발열 | 브레드보드마다 전원 1개, GND만 공통 |

## 📚 사용 기술

`ESP32` `Arduino` `MIT App Inventor` `Google Gemini API` `TFT_eSPI` `Adafruit NeoPixel` `Fusion 360` `3D Printing`

## 👤 만든 사람

**김민석** — 컴퓨터학부 · 최고조
