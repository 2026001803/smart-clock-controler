2026001803 조인철입니다.
# 스마트 디지털 시계 웹사이트 접속
동작영상 : https://www.youtube.com/watch?si=HOHIY5EWAIZHcj8w&v=PLlxTMgWaoM&feature=youtu.be
동작 웹사이트 : LCD에 연결된 와이파이 IP를 인터넷에 입력 후 접속 및 동작 http://IP번호입력/
## GitHub에 포함할 파일

ESP8266에 업로드할 때 아래 두 파일은 같은 Arduino 스케치 폴더에 있어야 합니다.

- `digital_clock.ino` — 시계 펌웨어와 웹/API 서버
- `dashboard_page.h` — 기기에서 제공하는 웹 화면

`web_control/index.html`은 웹 화면을 수정할 때 쓰는 원본 파일입니다. 업로드에 필수는 아니지만, 나중에 화면을 고치려면 함께 보관하는 것을 권장합니다. `README.md`는 안내 문서이며 펌웨어 실행에 필요한 파일은 아닙니다. `cloud_control/`은 이 IP 직접 접속 방식에 필요하지 않습니다.

Arduino IDE에는 ESP8266 보드 지원과 `LiquidCrystal_I2C`, `DHT sensor library` 라이브러리를 설치해야 합니다.

## 접속 방법

1. 시계에 펌웨어를 업로드하고 전원을 켭니다.
2. 시리얼 모니터를 **115200 baud**로 열고 `Clock dashboard: http://.../` 주소를 확인합니다. LCD에도 IP 주소가 표시됩니다.
3. 휴대폰이나 컴퓨터를 시계와 **같은 Wi-Fi**에 연결합니다.
4. 브라우저 주소창에 확인한 주소를 그대로 입력합니다. 예: `http://192.168.0.25/`

주소는 공유기에서 새로 할당될 수 있습니다. 접속이 안 되면 시리얼 모니터나 LCD에서 현재 IP를 다시 확인하세요. 주소는 `https://`가 아니라 `http://`로 시작합니다.

## 접속이 안 될 때

- 시리얼 모니터에 `WiFi connected`가 표시되는지 확인합니다.
- ESP8266은 **2.4GHz Wi-Fi**에 연결해야 합니다.
- 브라우저 기기도 시계와 같은 Wi-Fi에 연결해야 합니다. 게스트 Wi-Fi나 기기 간 통신 차단 설정에서는 접속이 안 될 수 있습니다.
- 이 웹페이지는 ESP8266에서 직접 제공됩니다. PC/휴대폰과 시계가 같은 로컬 네트워크에 있어야 합니다.

> **GitHub 공개 전:** `digital_clock.ino`의 Wi-Fi 비밀번호와 API 키가 실제 값이면 공개 저장소에 올리지 마세요. 업로드 전에 비밀값을 제거하거나 안전한 설정 방식으로 분리하세요.
