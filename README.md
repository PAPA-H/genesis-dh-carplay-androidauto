# 제네시스 DH 9.2" 무선 CarPlay + 유선 Android Auto 개선 프로그램 (`v7.2`)

2015 한국형 제네시스 DH 9.2" 순정 헤드유닛(DIS 2세대, Intel Atom i686, MeeGo 1.2, Linux 2.6.37, Python 2.6, glibc 2.15, 펌웨어 `DH.KOR.SOP.10.065`)에서 **순정 서명 펌웨어·루트 파티션(`/`)을 전혀 수정하지 않고** **무선 Apple CarPlay (CarLinkit CPC200-CCPA)**와 **유선 Android Auto (USB AOA 직접 연결)**를 듀얼로 실행하는 개선 프로그램입니다.

---

## 주요 기능 (`aahu oem-v7.2` / `dhcp oem-v6.2`)

* **유선 Android Auto (`androidauto/`, `aahu`)**:
  * 1280×720 30 FPS H.264 (`ffdec_h264` + `xvimagesink sync=false qos=false`, `max_unacked=3` + H.264 AUD 즉시 플러시 + 5초 주기 실측 FPS 계측 로그).
  * 2핑거 핀치 줌 포함 순수 멀티터치 Protocol B 브리지 (`dh-ui.py`, 8ms 드래그 코얼레싱, 듀얼 디스플레이 앞좌석 `Y<720` 자동 보정).
  * 순정 HUD 실시간 TBT 연동 (`aa-hud.py`, `0x0115`/`0x0123` 화살표·거리·카운트다운 막대 + `0x049B` 도로명, 순정 `AppNavi` 자동 양보 및 180초 신호대기 깜빡임 억제, ADAS/SCC CAN 송신 전면 차단).
  * 헤드라이트/터널 연동 자동 주간·야간 다크모드 (`LgeDBus_EventDayNightStatus` + `LgeDBus_EventLCDSetupInfo`).
  * 내비 음성 안내 믹싱 (`aa-mix.py` 사전 예열 + 비동기 드레인/150ms 테일 홀드 + `aa-voice.sh` 알림음 선점) 및 Gemini/어시스턴트 온디맨드 마이크 (`aa-mic.sh`, 32ms PCM 청크).
* **무선 Apple CarPlay (`carplay/`, `dhcp`)**:
  * CarLinkit VID `1314` 자동 감지 시 AA 자동 양보 / 탈착 12초 후 AA 자동 복귀.
  * 1280×720 30 FPS (`-f 30`), 깨진 비디오 싱크 자동 재기동(`C_FRAME`), 온디맨드 Siri/통화 마이크, `AppCamera` 후방카메라 최우선 양보, 야간모드 연동.
* **공통 안전 및 UI (`dh-ui.py`, `sd_patch/`)**:
  * 후방카메라(`AppCamera`) 최우선 양보 및 후진 종료(`R → D/P`) 0.6초 후 자동 복귀.
  * 우측 세로 대형 볼륨 OSD (`76×420`, `VOL`/`NAVI`/`MUTED`) + 워처 자동 재기동.
  * Linux 2.6.37 usbfs 단일 URB `16KB` Bulk USB 전송 준수 (`-121 EREMOTEIO` 원천 차단).
  * 원클릭 Windows SD카드 자동 패치·무결성 검증·순정 복원 도구 (`sd_patch/Patch-SD.cmd`, `sd_patch/Compare-Fix-SD.cmd`, `sd_patch/설치설명서.html`).

---

## 디렉터리 구조

```text
├── androidauto/   # Android Auto 리시버 소스 (src/aahu.c), 빌드 스크립트, 배포 파일, 테스트
├── carplay/       # CarLinkit CarPlay 리시버 소스 (src/dhcp.c), 빌드 스크립트, 배포 파일, 테스트
└── sd_patch/      # 차량 내비 SD카드 원클릭 패처, 검증/복구 스크립트, 최신 페이로드(v7.2), 설치설명서.html
```

## 정상 작동 중인 순정 내비 SD카드에 패치만 적용하는 방법

이미 차량에서 잘 사용 중인 순정 내비게이션 SD카드는 **포맷하거나 지도/펌웨어(`BIN/`, `LIB/`, `DATA/`, `HU/`)를 건드릴 필요 없이** 패치 파일 3개만 추가하면 됩니다.

### 방법 A. 원클릭 자동 패치 (권장 — Windows)

1. 이 저장소를 다운로드(또는 `git clone`)한 뒤, 현재 차량에서 잘 쓰고 있는 **순정 내비 SD카드**를 PC에 연결합니다.
2. `sd_patch/Patch-SD.cmd`를 더블클릭합니다.
   * PowerShell 명령으로도 실행 가능: `sd_patch\Patch-SD.cmd -Target E -Action apply` (드라이브 문자에 맞게 `E` 변경)
3. 메뉴에서 **`[1] 패치 적용`**을 선택합니다.
   * 기존 지도/펌웨어 파일은 전혀 건드리지 않습니다.
   * 순정 `AppUpgrade`는 자동으로 `AppUpgrade.stock.bak`으로 안전 백업됩니다.
   * `AppUpgrade`, `AA_INSTALL`(14개), `CP_INSTALL`(11개)만 복사한 뒤 전체 **MD5 무결성 검증(`PASS`)**을 자동 수행합니다.
4. Windows에서 **하드웨어 안전하게 제거** 후 SD카드를 차량 내비 슬롯에 삽입합니다.
5. **최초 1회만** 차량에서 **`홈 > 설정 > 시스템 정보 > 업데이트`**를 실행합니다.
   * 완료 시 화면 중앙 상단에 초록색 **`DH CarPlay + Android Auto PATCH INSTALLED OK!`** 배너가 4초간 표시됩니다.
   * 이후 새 버전 패치(`v7.2` → 차후 버전)로 SD카드만 갱신했을 때는 시동 후 약 25초 뒤 **자동 동기화·재적용**됩니다.

### 방법 B. 수동 복사만으로 패치 (스크립트 없이 직접 복사할 때)

1. 순정 SD카드 루트(예: `E:\`)에 있는 기존 `AppUpgrade` 파일 이름을 **`AppUpgrade.stock.bak`**으로 변경해 백업합니다.
2. `sd_patch/payload/` 안의 **아래 3개 항목만** SD카드 루트(`E:\`)로 그대로 복사합니다.
   * `AppUpgrade` (파일)
   * `AA_INSTALL` (폴더 전체 — 14개 파일 + `MD5SUMS`)
   * `CP_INSTALL` (폴더 전체 — 11개 파일 + `MD5SUMS`)
3. 안전 제거 후 차량에 삽입해 **`홈 > 설정 > 시스템 정보 > 업데이트`**를 1회 실행합니다.

### 순정 SD카드 원복 / 임시 끄기

* **1클릭 순정 복원**: `sd_patch/Patch-SD.cmd` → **`[2] 순정 복원`** (또는 `Patch-SD.cmd -Target E -Action restore`)
  * `AppUpgrade.stock.bak`을 원래 `AppUpgrade`로 되돌리고 `AA_INSTALL`/`CP_INSTALL`을 제거합니다.
* **일시 중지**: SD카드 안 `AA_INSTALL\disable` 또는 `CP_INSTALL\disable` 빈 파일을 만들면 해당 기능만 꺼집니다.
* 자세한 설치·사용·트러블슈팅 안내는 `sd_patch/설치설명서.html` 및 `sd_patch/작업기록-최종요약.md`를 참고하세요.

> ⚠️ **주의**: 본 저장소는 순정 서명 펌웨어 파일(`BIN/`, `LIB/`, `DATA/`, `HU/`)을 포함하지 않으며, 안전 관련 ADAS/SCC CAN ID에는 어떠한 메시지도 송신하지 않습니다.
