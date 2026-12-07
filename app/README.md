# App Inventor 프로젝트

`AI_Smart_Home.aia` — App Inventor에서 *Projects → Import project (.aia) from my computer*로 가져와 사용합니다.

## 🔑 API 키 설정

공개 저장소이므로 `ai_screen`의 `MyApiKey` 변수는 **빈 텍스트**로 올려 두었습니다.

1. [Google AI Studio](https://aistudio.google.com) → *Get API key*에서 키 발급
2. `ai_screen` → *Blocks* → `initialize global MyApiKey to " "` 블록의 빈 칸에 키 붙여넣기
3. *Build → Android App (.apk)*로 설치

## 화면 구성

| 화면 | 역할 |
|---|---|
| Screen1 | 블루투스 연결·주소 저장, 모드 선택 |
| main_page | 수동 모드 |
| auto_screen | 자동 모드 (취침 예약·빗물·습도 팬) |
| ai_screen | AI 채팅·음성 입력 |

확장 컴포넌트: `com.yusufcihan.DynamicComponents` (.aia에 포함)
