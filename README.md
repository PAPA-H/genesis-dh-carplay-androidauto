# 제네시스 DH 9.2" 3모드 안드로이드 오토 & 카플레이(무선 동글 · 유선 네이티브) 설치 (`R1.4.24`)

> [!CAUTION]
> **※ 본 자료는 개인 연구·취미 목적으로 공개되는 비공식 패치입니다.**
> **다운로드·설치·사용으로 발생하는 모든 민·형사상 법적 책임, 차량/기기 오동작·손상, 보증 제한 및 사고에 대한 책임은 전적으로 다운로드 및 사용하는 사용자 본인에게 있으며, 제작자는 일체 책임을 지지 않습니다.** *(반드시 안전한 정차 상태에서만 설정·조작하세요.)*

2015 제네시스 DH 9.2인치 순정 내비게이션에서 **기존 순정 기능(지도·후방카메라·라디오·블루링크)을 그대로 유지**하면서 **안드로이드 오토(유선)**, **애플 카플레이(CarLinkit 동글 무선)**, 그리고 **동글 없는 유선 네이티브 애플 카플레이(`dhwc`, 차량 내장 순정 Apple MFi 2.0C 칩 연동 · HUD/음악/마이크/자동 실행 · 전 모드 180 DPI)** 를 사용할 수 있게 해주는 패치입니다.

> ✅ **안심하세요**: 사용 중인 내비 SD카드를 포맷하지 않으며, 지도 파일은 전혀 건드리지 않습니다. 원할 때 버튼 한 번으로 원래 순정 상태로 되돌릴 수 있습니다.

> [!TIP]
> **⏪ 이전 버전으로 되돌리기 / 완전 순정 복원 (`recover`)**
> * **이전 버전 롤백**: GitHub **[전체 릴리즈 목록](https://github.com/PAPA-H/genesis-dh-carplay-androidauto/releases)**(예: [`R1.0.1`](https://github.com/PAPA-H/genesis-dh-carplay-androidauto/releases/tag/R1.0.1) · [`R1.0.0`](https://github.com/PAPA-H/genesis-dh-carplay-androidauto/releases/tag/R1.0.0))에서 원하는 버전의 ZIP을 받아 `Patch-SD.cmd` → **`1`** 실행 후, 차량에서 **`업데이트` 1회** 누르면 즉시 해당 버전으로 돌아갑니다.
> * **완전 순정 복원 (`recover`)**: **[`recover` 릴리즈](https://github.com/PAPA-H/genesis-dh-carplay-androidauto/releases/tag/recover)** (`Genesis_DH_Recover_Stock.zip`)의 **`Patch-Recover-SD.cmd`** 를 실행(또는 `AppUpgrade` 1개만 SD 최상위에 복사)한 뒤 차량에서 **`홈` → `설정` → `시스템 정보` → `업데이트`를 1회** 누르면 차량 내부(`/rw_data`, `myip.sh`)와 SD카드 패치 파일이 모두 제거되어 **100% 공장 순정 상태**로 돌아갑니다. *(복원 전 기존 로그는 `DH_LOGS\`에 자동 보존)*

---

## ⚠️ 세부 면책 및 라이선스 안내 (`MIT License`)

* 본 프로젝트는 **현대자동차(주)·제네시스·LG전자·Google·Apple·CarLinkit과 어떠한 공식 제휴·승인·보증 관계도 없습니다.**
* 제작자 및 기여자는 본 소프트웨어의 동작·안정성·특정 목적 적합성에 대해 어떠한 명시적·묵시적 보증도 하지 않습니다. (`MIT License`, "AS IS")
* **본 파일을 다운로드하거나 설치하는 것은 위 면책 조항 전체에 동의한 것으로 간주됩니다.** 동의하지 않으시면 다운로드 및 설치를 중단해 주세요.

---

## 📱 [필수!] 안드로이드 폰 사전 설정 (최초 1회)

> ⚠️ **이 설정을 안 켜면 차량에 케이블을 꽂아도 연결되지 않습니다!** (안드로이드 폰 사용자 필수)

1. 스마트폰 **`설정`** → **`연결된 기기`** (또는 `애플리케이션`) → **`Android Auto`** 열기
2. 화면을 **맨 아래**까지 내려 **`버전`** 글자를 **10번 연속 빠르게 터치**
3. *"개발자 설정을 허용하시겠습니까?"* 팝업이 뜨면 **`확인`** 누르기
4. 오른쪽 위 점 3개 **`⋮`** → **`개발자 설정`** 들어가기
5. 아래로 내려 **`알 수 없는 출처`** 에 **체크 ✅** *(가장 중요!)*
6. *(권장 확인)* **`애플리케이션 모드`** = `출시` / **`비디오 해상도`** = `차량 및 휴대전화에서 최대 720p까지 협상 허용` 그대로 두기
7. **차량에 처음 케이블 연결 시**:
   * 폰 화면에 뜨는 권한 허용 팝업은 모두 **`허용`**
   * USB 연결 모드가 뜨면 **`파일 전송 / Android Auto`** 선택
   * 음악 소리는 평소처럼 차량 **순정 블루투스**로 연결해 들으세요. *(내비 안내음성은 자동 믹싱)*

---

## 🛠️ 초간단 설치 방법 (5단계 · 약 3분)

### 1단계. 패치 파일 내려받기
* 오른쪽 **`Releases`** 에서 **`Genesis_DH_CarPlay_AA_R1.4.24.zip`** 을 클릭해 내려받습니다. *(또는 오른쪽 위 초록색 **`<> Code`** → **`Download ZIP`**)*
  * `R1.4.24`는 PC 시험만 통과했고 **실차 확인 전**입니다. 문제가 있으면 [`R1.4.18`](https://github.com/PAPA-H/genesis-dh-carplay-androidauto/releases/tag/R1.4.18)로 되돌릴 수 있습니다.
* 내려받은 압축 파일(`.zip`)을 **바탕화면**에 압축 풀기

### 2단계. 차량 내비 SD카드 PC에 꽂기
* 차에서 잘 쓰던 순정 내비게이션 SD카드를 빼서 PC에 꽂습니다.

### 3단계. 자동 패치 실행
1. 압축 푼 폴더 안의 **`sd_patch`** 폴더를 엽니다. *(Release ZIP은 바로 보입니다)*
2. **`Patch-SD.cmd`** 를 더블클릭합니다. *(파란 창 "Windows의 PC 보호"가 뜨면 `추가 정보` → `실행` 클릭)*
3. 검은 창이 뜨면 키보드에서 **`1`** 을 누르고 **엔터(Enter)** 를 누릅니다.

### 4단계. 완료 확인 후 SD카드 뽑기
1. 화면에 **`PASS`** (패치 정상) 문구가 뜨면 창을 닫습니다.
2. PC 화면 오른쪽 아래 작업표시줄에서 **하드웨어 안전하게 제거**를 누른 뒤 SD카드를 뽑습니다.

### 5단계. 차량에 꽂고 업데이트 1번 누르기
1. SD카드를 차량 내비 슬롯에 꽂고 시동을 겁니다.
2. 차량 화면에서 **`홈` → `설정` → `시스템 정보` → `업데이트`** 를 **딱 1번** 누릅니다.
3. 화면 위쪽에 초록색 **`PATCH INSTALLED OK!`** 안내가 뜨면 설치 완료! *(재시동 후 바로 사용 가능)*

---

## 🚗 차량에서 쓰는 법

* **안드로이드 폰 (Android Auto · 유선)**: USB 케이블만 꽂으면 자동 실행됩니다.
* **아이폰 (CarPlay · 무선 — 순정 블루투스 직결 권장)**: **CarLinkit CPC200-CCPA** 동글을 차 USB에 꽂고 아이폰 블루투스/CarPlay 연결.
  * **🎙️ 아이폰 권장 설정 (`DHCP_BT_AUDIO=1`)**: SD카드 `CP_INSTALL\dhcp.conf` 파일에 **`DHCP_BT_AUDIO=1`** 한 줄을 넣고 아이폰을 차량 순정 블루투스에 직결(오디오 소스 BT)하면, **차량 순정 HFP 마이크(통화·Siri 완벽 동작)·순정 스피커·물리 볼륨 노브·핸들 버튼**을 에코 없이 가장 안정적으로 사용할 수 있습니다. *(구형 동글 펌웨어 `2022.04`에서도 Siri 마이크 정상 동작!)*
* **음성인식 (Siri / Google 어시스턴트) — 휴대폰 블루투스 연결 필수 (`R1.4.16`)**:
  * **핸들 음성인식 버튼** 또는 **DIS `BACK` 0.65초 길게 누르기**: 세 모드 모두 차량 순정 블루투스 핸즈프리로 음성인식을 시작합니다. 휴대폰이 블루투스로 연결돼 있지 않으면 안내가 표시됩니다. *(유선 CarPlay에서 실차 확인, Android Auto는 아직 실차 미확인)*
  * **순정 음성인식·경로검색 화면(`AppVR`)은 표시되지 않습니다.** 다시 쓰려면 SD카드 최상위에 빈 파일 `enable-stock-vr`를 넣으세요. SOS·전화·후방카메라는 그대로입니다.
* **아이폰 (동글 없는 USB 화면 미러링 · 보기 전용)**: 동글 없이 아이폰을 USB 직결 후 화면 왼쪽 위 **미러링 버튼**(폰→화면 아이콘) 터치 → 최초 1회 아이폰 **`이 컴퓨터 신뢰`** 허용 *(소리는 차량 순정 블루투스 유지, 터치 시 우측 상단 `[ X EXIT ]` 또는 DIS `HOME`/`BACK`으로 종료. iOS 16 이하 지원 — iOS 17/18은 Apple USB Valeria 프로토콜 차단으로 CarLinkit 무선 CarPlay 사용을 권장합니다)*.
* **후방카메라**: **후진(R)** 시 즉시 순정 후방카메라로 전환되고, **주행(D/P)** 시 자동으로 다시 돌아옵니다.
* **순정 화면 ↔ 전환**: 차량 **`HOME` / `NAVI` / `RADIO` / `SETUP`** 버튼으로 순정 이동, 순정 홈 버튼 옆의 **Android Auto**(A 모양 화살표) / **CarPlay**(고리와 재생 화살표) 아이콘 버튼으로 다시 복귀. 이 아이콘은 **순정 홈 화면에서만** 보입니다(`R1.4.23`부터, 순정 내비에서는 `HOME`을 먼저 누르세요). *(CarPlay도 연결 시 Android Auto와 동일하게 자동 화면 전환)*
* **안내음 크기 조절 & 순정 겹침 방지**: AA·CarPlay 화면 위에 플로팅 버튼 없이, **DIS 다이얼 클릭을 0.7초 길게 누르면** 화면 중앙에 **순정 내비 음성안내(`0x02`) · 알림/믹스(`0x70`) 음량 조절 메뉴(`0~45`)**가 열립니다. **조그 다이얼 회전으로 ± 조절**, 짧은 클릭/상하 틸트로 항목 전환, `BACK`(또는 10초 무조작)으로 닫으며 순정 `AppNavi`와 동일한 경로(`0x0113`)로 즉시 반영됩니다 *(예전 플로팅 버튼 복원은 `show-vol-btn`, 메뉴 완전 비활성은 `disable-vol-menu` 파일 추가)*. AA·CarPlay 화면이 떠 있는 동안 순정 내비 음성과 HUD 순정 제한속도 아이콘이 자동으로 가려지고 순정 내비(`AppNavi`) CPU 우선순위만 `nice +10`으로 낮춰 **720p 무드롭 영상과 스마트 크루즈(SCC) 도로 정보를 동시에 유지**하며, 순정 화면·후방카메라로 나가면 즉시 원복됩니다.

<details>
<summary>⚙️ 고급 설정 / 개별 기능 끄기 (필요할 때만 사용)</summary>

| 기능 | 변경 / 끄는 방법 (`dhcp.conf`는 SD `CP_INSTALL/dhcp.conf`에 넣어도 바로 적용) |
|---|---|
| CarPlay 중 순정 내비 음성 차단 끄기 | SD `CP_INSTALL`에 빈 파일 `disable-navi-mute` 또는 `dhcp.conf`에 `DHCP_NAVI_MUTE=0` |
| Android Auto 중 순정 내비 음성 차단 끄기 | SD `AA_INSTALL` 폴더에 빈 파일 `disable-navi-mute` |
| AA·CarPlay 중 순정 내비 CPU 양보(`nice +10`) 끄기 | SD `AA_INSTALL` 또는 `CP_INSTALL` 폴더에 빈 파일 `disable-navi-pause` |
| AA·CarPlay 중 CPU-0 코어 고정(`sched_setaffinity`) 끄기 | SD `AA_INSTALL` 또는 `CP_INSTALL` 폴더에 빈 파일 `disable-cpu-pin` |
| CarPlay HUD 길 안내 끄기 | `dhcp.conf`에 `DHCP_HUD=0` *(2023+ 동글 펌웨어 지원, 2022.04 구형은 미지원)* |
| AA·CarPlay 중 순정 내비 경로를 HUD·계기판에 다시 표시 | 기본은 **휴대폰 내비가 항상 우선**입니다(순정 경로는 바로 지워짐, 순정 내비 자체와 스마트 크루즈 도로 정보는 계속 동작). 예전처럼 순정 경로를 우선하려면 SD `AA_INSTALL`·`CP_INSTALL`·`WC_INSTALL` 중 한 곳에 빈 파일 `enable-stock-navi-hud` |
| 음성인식 중 순정 화면 가림(깜빡임 방지) 끄기 | 해당 모드의 SD 폴더에 빈 파일 `disable-voice-veil` |
| HUD 전체 끄기 (제한속도 숨김 포함) | SD `AA_INSTALL` 또는 `CP_INSTALL` 폴더에 빈 파일 `disable-hud` |
| HUD 순정 제한속도/단속 아이콘(`0x01E5`) 계속 표시 | SD `AA_INSTALL` 또는 `CP_INSTALL` 폴더에 빈 파일 `disable-hud-speed-hide` *(길안내 HUD는 유지)* |
| 계기판 iPod 미디어 제목/재생시간(`0x0114`+`0x048F`) 켜기 (선택) | 기본 꺼짐 *(순정 BT↔iPod HUD 아이콘 반복 방지)* — 필요 시 SD `AA_INSTALL` 또는 `CP_INSTALL`에 빈 파일 `enable-cluster-media` 추가 |
| 유선 네이티브 CarPlay (`WC_INSTALL` · `dhwc`, 동글 없이 케이블 연결) 켜기 | 기본 꺼짐 *(순정 iPod 보호)* — `Patch-SD`가 켤지 물어보면 `Y`, 또는 SD `WC_INSTALL`에 빈 파일 `enable` 추가(`R1.4.22`부터 `enable.txt`도 인식). 첫 연결 때는 아이폰 잠금을 풀고 "신뢰"와 CarPlay "허용"을 누르세요. 세부 설정은 `wc.conf.example`을 `wc.conf`로 복사해 사용 |
| 유선 CarPlay 소리 경로 | `wc.conf`의 `WC_BT_AUDIO=1` *(기본값: 음악·Siri·통화 모두 차량 순정 블루투스, 아이폰 블루투스 연결 필요)* / `0` = USB 소리 *(실험, 차량 마이크는 무음)* |
| 유선 CarPlay 길 안내 음성만 순정 내비 음성 채널로 내기 (실험, `R1.4.20`, 실차 미확인) | `wc.conf`에 `WC_NAV_SPLIT=1` *(기본 `0`, `WC_BT_AUDIO=1` 필요)*. 음악·Siri·통화는 블루투스 유지. 아이폰이 음악·Siri를 케이블로 옮기면 다음 연결부터 저절로 꺼지며, `2`로 바꾸면 다시 켜짐 |
| 순정 블루링크 경로가 3G 음영에서 로컬 경로로 바뀌는 현상 완화 (실차 검증 필요) | `sd_patch\bluelink_fix\Apply-Bluelink-Fix.cmd` 실행 — 원리·설정·복원은 [`BLUELINK_FIX.md`](BLUELINK_FIX.md) |
| 순정 내비 음성 볼륨 조절 메뉴(DIS 0.7초 길게 누르기) 끄기 / 플로팅 버튼 복원 | 끄기: `disable-vol-menu` / 플로팅 버튼 복원: `show-vol-btn` (SD `AA_INSTALL`·`CP_INSTALL`·`WC_INSTALL`) |
| 순정 Intel EMGD HW H.264 가속(`MixVideo`) 끄기 | **`R1.4.24`부터 기본 켜짐**(CarPlay는 실차 확인, AA는 실차 미확인). 화면이 깨지거나 검게 나오면 SD `AA_INSTALL`(AA), `CP_INSTALL`(동글·유선 CarPlay) 또는 `WC_INSTALL`(유선 CarPlay만) 폴더에 빈 파일 `disable-mixvideo` *(또는 `AAHU_MIXVIDEO=0` / `DHCP_MIXVIDEO=0`)*. 오류·3초 정지 시 `dh-h264dec`로 자동 복구 |
| CarPlay 마이크를 차량 마이크로 전환 (실험) | `dhcp.conf`에 `DHCP_MIC_OWNER=os` *(기본값 `phone` = 아이폰 자체 마이크)* |
| CarPlay / AA 화면 배율 변경 | CarPlay: `dhcp.conf`에 `DHCP_DPI=180` *(기본값 `180`)* / AA: `AAHU_DPI=180` *(80~320, 기본값 `180`)* |
| CarPlay 디코더 옵션 변경 | `dhcp.conf`에 `DHCP_DEC_OPTS="-t 1 -l default"` *(기본값; 시험용 2스레드는 `-t 2 -T frame -l default`)* |
| CarPlay 블루투스 직결 모드 (**아이폰 권장**: 순정 BT 오디오·HFP 마이크·물리 볼륨) | SD `CP_INSTALL\dhcp.conf`에 `DHCP_BT_AUDIO=1` |
| 일부 차량 후방카메라 색감 이상(분홍/녹색) 시 Xv Blend 포트 우회 | CarPlay: `CP_INSTALL\dhcp.conf`에 `DHCP_XV_PORT=64` / AA: `AA_INSTALL\aahu.conf`에 `AAHU_XV_PORT=64` |
| 화면 우측 상단 볼륨 바 다시 표시 | SD `AA_INSTALL` 또는 `CP_INSTALL` 폴더에 빈 파일 `show-volpill` |

</details>

---

## 🐛 버그 제보 & 차량 로그 보내기 (개선 참여)

사용 중 끊김·마이크·HUD·화면 문제나 개선 의견이 있으면 **차량 로그 1개**만 올려주시면 빠르게 개선할 수 있습니다!

1. 주행 후 시동을 끄기 전에 차량에서 **`홈` → `설정` → `시스템 정보` → `업데이트`** 를 1번 누릅니다. *(순정 지도 보호를 위해 주행 중에는 SD에 쓰지 않고, 정차 후 업데이트 시 최신 로그를 SD로 안전하게 복사합니다)*
2. 차량에서 뺀 SD카드를 PC에 꽂습니다.
3. `sd_patch` 폴더 안의 **`Collect-Logs.cmd`** 를 더블클릭합니다.
   * 바탕화면에 **`DH_Logs_날짜.zip`** 파일이 자동 생성됩니다. *(휴대폰 시리얼·블루투스 주소는 자동 가림 처리)*
4. 이 페이지 위쪽 **`Issues`** → **`New issue`** → **`🐛 버그 제보 / 차량 로그 제출`** 클릭 후, 바탕화면의 ZIP 파일 1개를 글쓰기 창에 끌어다 놓아주세요!

---

## ↩️ 원래 순정 상태로 되돌리기

1. SD카드를 PC에 꽂고 **`Patch-SD.cmd`** 를 더블클릭합니다.
2. 키보드에서 **`2`** (순정 복원)를 누르고 **엔터**를 누르면 원래 순정 SD카드로 완벽 복구됩니다.

> 💡 더 자세한 그림 설명서는 `sd_patch` 폴더 안의 **`설치설명서.html`** 을 더블클릭해 보세요.

---

<details>
<summary>🔧 개발자·기술 정보 보기 (클릭해서 펼치기)</summary>

* **대상 기종**: 2015 한국형 제네시스 DH 9.2" DIS 2세대 (Intel Atom i686, MeeGo 1.2, Linux 2.6.37, Python 2.6, glibc 2.15, `DH.KOR.SOP.10.065`)
* **최신 버전**: `R1.4.24 (v9.24)` *(AA·동글 CarPlay·유선 CarPlay 공통)*
* **주요 기능**: 최신 FFmpeg 4.4.9 SSSE3 네이티브 XvShm 디코더(`dh-h264dec`, **720p HD 무드롭 — 실차 AA 20~30 FPS · CarPlay 19.3~20.0 FPS 0 drops**), **무-시그널 `AppNavi` 스레드별 `nice +10` CPU 양보**(스마트 크루즈 1Hz 도로정보 유지 + `AppNavi` 크래시/중복 실행 원천 차단), CarPlay **연결 시 0.3초 자동 전환** · **VideoFocus(`501`/`12`) 즉시 복귀** · **AA 동일 화면 우선순위** · **HUD TBT 연동(`DHCP_DASHINFO=7`, 2023+ 동글 펌웨어)** · **아이폰 자체 마이크(`DHCP_MIC_OWNER=phone`)**, **AA·CarPlay 화면 중 순정 내비 음성 차단(`AAHU_NAVI_MUTE` / `DHCP_NAVI_MUTE`) & HUD 순정 제한속도(`0x01E5`) 숨김**, `MediaAck` 백프레셔, **DIS 조그다이얼 & 핸들 음성버튼**, **순정 내비 음량으로 안내음 조절(화면 볼륨 바 기본 숨김) + ALSA Line-Out 자동 언뮤트**, **CarPlay AUX 동시 출력(`0x70` 믹스) 및 BT 직결 무-메아리·HFP 분리**, 순정 HUD TBT 연동(ADAS/SCC CAN 송신 전면 차단), 무-끊김 AA·CarPlay 안내음성 스트리머, 차량 I2S 마이크 클럭(`libDHAVN_gpioCtl` `0x741b`/`0x741c`) 안전 제어 및 순정 `card 1` 점유 보호, 헤드라이트 동기 자동 주·야간 다크모드, 우측 세로 볼륨 OSD, 16KB 단일 URB USB 안정화.
* **수동 복사 설치**: SD카드 루트의 기존 `AppUpgrade`를 `AppUpgrade.stock.bak`으로 이름 변경 후 `sd_patch/payload/`의 `AppUpgrade`, `AA_INSTALL`, `CP_INSTALL`, `WC_INSTALL` 항목 복사.
* **폴더 구성**: `androidauto/`(AA·`dh-h264dec` C 소스·LGPL 고지·빌드), `carplay/`(CarPlay C 소스·빌드), `wiredcarplay/`(유선 네이티브 CarPlay `dhwc` 모듈형 C99 소스·빌드), `sd_patch/`(SD 자동 패처·로그 수집기·페이로드·설치설명서·기술기록·진단도구).

</details>

---

## 🙏 참고 및 감사의 글 (Acknowledgements)

본 프로젝트의 **`R1.1.0`** 고도화(HUD 목적지·남은 거리/시간·300m 정밀 게이지, 계기판 iPod 미디어 표시 및 비례폭 마키 스크롤, 순정 경로탐색 `0x09` 일시정지·`status 0` 400ms 디바운스, 그리고 2014 DH 순정 `MixVideoDecoderH264 ! MixVideoSink` 하드웨어 가속 활용 단서)는 **2018년식 제네시스 G80 순정 GCS를 2014~2015 DH에 이식해 실차 검증 결과를 오픈소스로 공개해 주신 [`emrdole-kr/genesis-dh-g80-gcs-aa`](https://github.com/emrdole-kr/genesis-dh-g80-gcs-aa) (MIT License)** 프로젝트의 연구 성과와 실차 프로토콜 분석을 깊이 참고하여 우리 순정 비침습(`aahu` + `dhcp` + `aa-hud.py`) 아키텍처에 맞게 독자 재구현했습니다.

귀중한 실차 분석과 프로토콜 지식을 커뮤니티에 아낌없이 공유해 주신 **`emrdole-kr`** 님께 진심으로 감사드립니다.

---

## ✅ 지금까지 개선된 내용 (`v1` → `R1.4.24`)

### 한눈에 보기 (`R1.1.0` 정식 릴리즈 현황)

| 항목 | 바뀐 점 | 실차 확인 |
|---|---|---|
| Android Auto / CarPlay 720p 영상 & 배율 | 네이티브 `dh-h264dec` + `AppNavi nice +10` + `CPU 0` 고정 + **AA·CarPlay DPI 180 통일** + **순정 `MixVideo` HW 가속(`R1.4.24`부터 기본 켜짐, 자동 폴백 포함)** | ✅ 적용 (`R1.1.0`) |
| 순정 HUD 확장 안내 (AA · CarPlay 공용) | 회전 화살표·도로명 + **목적지명(`0x49B F4`)·남은 거리/시간/실시간 나침반(`0x0506`)·300m 정밀 게이지·`0x09` 경로탐색 20초 양보·400ms 디바운스** + 제한속도 아이콘 독립 스위치(`disable-hud-speed-hide`) | ✅ 적용 (`R1.1.0`) |
| 계기판 iPod 미디어 표시 (AA · CarPlay 공용) | **곡 제목·가수·실시간 재생시간(`0x0114`+`0x048F`) + 비례폭 마키 스크롤 + 정확한 KS X 1001 2,350자 한글 필터 + 순정 라디오/BT 양보** (`disable-cluster-media`로 끄기 가능) | ✅ 적용 (`R1.1.0`) |
| 안전주행 경고음 & 순정 내비 음성 겹침 차단 | `aa-mix.py` root 비동기 `Line-Out(numid=3)` 자동 언뮤트 + `plughw:0,0` 가드로 안전주행 과속음 무음·겹침 차단 | ✅ 적용 (`R1.0.1`) |
| 핸들 음성버튼 (Siri / Gemini) & 키 보호 | `event1 code=59` 직접 라우팅 + VR 직후 배경 `AppNavi` 1회 흡수(전화/라디오/홈/카메라 보호) + 비전환 키(65) FPS 드롭 방지 | ✅ 적용 (`R1.0.1`) |
| 후방카메라·스마트 크루즈(SCC) 안전성 | 후진 시 `<=100ms` 최우선 전환, `AppNavi` 무중단(`nice +10`)으로 SCC 도로정보 유지·중복 실행 0건 | ✅ 정상 (`R1.0.0`) |
| 상단 아이콘 버튼 & 볼륨 바 숨김 | 순정 홈 버튼과 같은 은색 아이콘 버튼 적용, 화면 볼륨 바 기본 숨김 | ✅ 정상 |
| 차량 내장 마이크 (`plughw:1,0,3` + GPIO) | I2S 클럭(`0x741b`/`0x741c`) 7ms 안전 복구·순정 `card 1` 보호·`p=4096` 진단. BT 직결(`DHCP_BT_AUDIO=1`)은 순정 HFP 마이크 사용 | 🔧 진행 중 *(루프 마이크 경로 진단 중)* |
| CarPlay HUD 길 안내 & 화면 배율 (`DPI`) | `DHCP_DASHINFO=7` · `DHCP_DPI=180` · `hn.dist_valid` 거리 정합성 보강 | ⚠️ 동글 펌웨어 의존 *(2022.04 구형은 미지원, 2023+ 필요)* |
| 동글 없는 iPhone USB 미러링 (`imirror`) | USB 직결 + Valeria 720p 미러링 | ⚠️ iOS 16 이하 *(iOS 17/18 Apple USB 차단)* |

### 버전별 상세

* **유선 CarPlay 실사용화 · 음성 블루투스 통일 · 휴대폰 내비 HUD 우선 (`R1.4.1` → `R1.4.24`)**:
  * **`R1.4.24`** *(PC 시험만 통과, 실차 미확인)*: 전화가 오면 순정 전화 화면이 먼저 나오고, 그 화면이 닫히면 AA·CarPlay로 저절로 복귀(통화가 이어지는 중에도). 전화 전에 순정 화면을 쓰고 있었거나 `HOME`·`MAP`을 누르면 순정 화면 유지. 유선 CarPlay에서 아이폰이 연결만 열어 두고 화면을 보내지 않을 때 자동 재시도. 하드웨어 영상 가속(`MixVideo`)을 기본으로 켜서 버벅임 감소
  * **`R1.4.23`** *(PC 시험만 통과, 실차 미확인)*: AA·CarPlay로 돌아가는 아이콘을 순정 홈 화면에서만 표시
  * **`R1.4.22`** *(PC 시험만 통과, 실차 미확인)*: 유선 CarPlay를 처음 쓰는 차량 지원. 잠금 해제·"신뢰"·"허용" 안내를 차 화면에 한글로 표시, 보안 키를 아이폰 전환 전에 미리 생성, 음성 분리(`WC_NAV_SPLIT=1`) 때문에 화면 전에 끊기면 자동으로 끄고 재연결, `Patch-SD`가 유선 CarPlay를 켤지 질문하고, 업데이트할 때 사용자 설정(`*.conf`, `enable*`, `disable*`, `show-*`)을 지우지 않음
  * **`R1.4.21`** *(PC 시험만 통과, 실차 미확인)*: 유선 CarPlay 첫 연결 시간 단축(영상 디코더·페어링 계산 미리 준비, 필요한 파일 미리 읽기)
  * **`R1.4.20`** *(PC 시험만 통과, 실차 미확인)*: 유선 CarPlay 길 안내 음성만 순정 내비 채널로 내는 선택 기능(`WC_NAV_SPLIT=1`, 기본 꺼짐). `R1.4.19`의 주 오디오 "절대 금지" 선언을 되돌리고, 케이블로 온 음악·Siri를 버리지 않고 재생. CAN 연결 실패 시 터치가 끊길 수 있던 중복 닫기 수정
  * **`R1.4.18`**: AA·CarPlay 중 휴대폰 내비가 항상 HUD 우선, 음성 버튼 누를 때 순정 화면 깜빡임 가림, 유선 CarPlay 길 안내 정보 요청 방식 개선
  * **`R1.4.16`**: 세 모드의 음성인식을 차량 순정 블루투스 한 경로로 통일, 순정 음성인식 화면(`AppVR`) 숨김
  * **`R1.4.15`**: 유선 CarPlay 터치·조그, Siri 종료 처리, SOS 화면 보호
  * **`R1.4.4` ~ `R1.4.14`**: 유선 CarPlay 연결·화면 표시 안정화 *(`R1.4.14`부터 실차에서 화면 표시 확인)*, 부팅 때마다 뜨던 순정 "업데이트 완료" 팝업 제거
  * **`R1.4.1` ~ `R1.4.3`**: 순정 블루링크 경로 변경 완화([`BLUELINK_FIX.md`](BLUELINK_FIX.md)), 안내 음량 표시 되돌아감 수정

* **유선 네이티브 CarPlay 풀 스택 + 순정 HUD TBT·음악/재생목록 연동 (`R1.3.0` · 실물 아이폰 USB 벤치 검증 + Claude Opus · Codex `gpt-6-astra xhigh` 교차감사 P0 전량 수정)**:
  * **실물 아이폰(`05ac:12a8`) 벤치 검증 완료**: 노트북 USB 패스스루 환경에서 실제 아이폰에 `0xC0/0x52 wIndex=4` 전환(`cfg5`/`cfg6` 비-Valeria `usbmux + CDC-NCM` 노출) → `usbmux v2` → `lockdownd(62078)` Trust 페어링 + `TLS-ECDHE-RSA-WITH-AES-256-GCM-SHA384` → `StartService("com.apple.carkit.service")` → **6바이트 iAP2 Detect (`FF 55 02 00 EE 10`)** → `SYN`/`SYN+ACK` → `0xAA00 RequestAuthenticationCertificate` 수신까지 실물 아이폰으로 검증 완료.
  * **모듈형 C99 유선 CarPlay 풀 스택 (`dhwc`, 6개 모듈 + static mbedTLS 2.28.8, i386 Atom SSSE3 `GLIBC <= 2.2`)**:
    * `wc_mfi.c`: 순정 I2C MFi 코프로세서(`WC_PROBE_I2C=1`) + 사용자 SW 인증서(`WC_INSTALL/mfi/accessory.p7b`+`accessory.pk8`, `0700`/`0600`) 단일 백엔드 서명기
    * `wc_usbmux.c`: `usbmux v2` + `lockdownd(62078)` RSA-2048 호스트 인증/페어링/TLS + `com.apple.carkit.service` 클라이언트
    * `wc_iap2.c`: iAP2 링크 계층 + MFi 인증(`0xAA00..0xAA05`) + CarPlay 식별(`0x1D01`, `0x001E` HUD 디스플레이 컴포넌트) + **순정 HUD TBT 길안내(`0x5200..0x5203` → `aa-hud.py` `0x0115`/`0x0123`/`0x0506`/`0x049B`)** + **순정 클러스터/HUD 음악 NowPlaying(`0x5000..0x5002` → `mmeta`/`mstat` `0x0114`/`0x048F`)** + **미디어 라이브러리/재생목록(`0x4C00..0x4C04`, `/tmp/dhwc-playlist.txt`)** 연동
    * `wc_ncm.c`: 무-커널의존 유저스페이스 `CDC-NCM` NTB16(`<=16KB` 단일 URB, `cfg5` 첫 번째 인터럽트 포함 NCM `if=2/3` 우선) + IPv6 EUI-64 + RFC 4861 NDP(NS/RS/DAD) + mDNS+TXT(`:5353`) + TCP/UDP 엔진
    * `wc_airplay.c`: CarPlay AirPlay RTSP `:7000` + **Curve25519(X25519) + HKDF-SHA512 + ChaCha20-Poly1305** + `/auth-setup` + HID 터치/조그 디스크립터 + 분할 TCP 128B AVCC → Annex-B+AUD 변환기
  * **Opus · Codex 감사 P0 전량 수정**: `dh-ui.py` Mode 2 CCPA `'session ended'` 회귀 차단, `dhwc` 전용 `xwin_thread` (`AppCamera` 후진 및 HOME 전환 시 40ms 감시·디코더 프로세스 그룹 즉시 정지), 논블로킹 싱크 파이프 + `execve` + 좀비 방지/5초 리스폰 쿨다운, `wc_airplay.c` 32비트 정수 오버플로 차단, `wc_mfi.c` `fd` 중복 닫기 수정, `run-dhwc.sh` 터치 장치 자동감지 및 `WC_CLUSTER_MEDIA=1`(순정 BT/라디오 양보 유지로 아이콘 깜빡임 없음) 적용.

* **3모드 통합 중재기 & 유선 CarPlay Phase 1 엔진 (`R1.2.0` · Claude Opus · Codex `gpt-6-astra xhigh` 설계·코드 2회 교차검증 완료)**:
  * **단일 커널 `flock` 3모드 중재기 (`dh-arbiter.py`)**: 기존 3개 독립 슈퍼바이저(`start-aa.sh`/`start-cp.sh`/`start-im.sh`)의 경합·고아 프로세스·중복 실행 위험을 제거하고, `/rw_data/dh-session.lock` 단일 커널 락 + `IDLE → STARTING → ACTIVE → STOPPING → IDLE` 상태 머신 + 고유 `DH_SESSION=<token>` 전체 프로세스 스윕으로 **1) 유선 AA**, **2) CarLinkit CCPA 무선/유선 CarPlay**, **3) 유선 네이티브 CarPlay (`WC_INSTALL` / `dhwc`)** 3모드를 무충돌로 통합 중재 *(우선순위: CCPA > AA/WC, AA↔WC 세션 중 상호 비선점, 56회 연속 플러그/언플러그/선점 스트레스 테스트 잔류 프로세스 0건 통과)*.
  * **전 경로 `SIGCONT` 완전 제거 & 업데이트 직렬화 (`AppUpgrade`, `recover/AppUpgrade`, `install.sh`)**: `AppNavi` 크래시(`0xc99`)를 유발할 수 있는 잔여 `SIGCONT` 호출을 전체 배포·복원 스크립트에서 완전 제거, `AppUpgrade`에 `/rw_data/dh-update.lock` 커널 `flock` 직렬화 및 `MD5SUMS` 최종 커밋 적용, 구형 `IM_INSTALL` 자동 은퇴 처리.
  * **유선 네이티브 CarPlay 엔진 `dhwc` (Phase 1, C99 i386 `GLIBC <= 2.1`, Atom SSSE3, opt-in `enable`)**: 일반 USB Host 포트용 `0xC0/0x52 wIndex=4` 전환 + 동적 비-Valeria(`ff/2a/ff` 거부) `usbmux + CDC-NCM` 디스크립터 탐색 + `GET_NTB_PARAMETERS` + 전 종료 경로 `wIndex=0`/드라이버 원복 + `iAP2 0x5200..0x5202 → aa-hud.py` HUD TBT 번역기(`--test-iap2-hud` 검증 완료) + `dh-ui.py`/`aa-hud.py` 전용 `wc` 모드 추가.

* **HUD 아이콘 버그 수정 & 순정 내비 음성 볼륨 메뉴 (`R1.1.2`)**:
  * **HUD 전방 블루투스 ↔ iPod 아이콘 주기적 반복 오류 완전 해결 (`aa-hud.py`)**: `R1.1.0`에서 기본 활성화되었던 계기판 iPod 미디어(`CAN 0x0114 HU_OpState=0x61`)가 순정 블루투스/라디오의 `0x0114`와 30초 주기로 경합하며 HUD 전방에 블루투스·iPod 아이콘이 번갈아 깜빡이던 문제를 수정. 계기판 iPod 미디어 송신을 **기본 꺼짐(opt-in `enable-cluster-media`)**으로 전환하고, opt-in 시에도 순정 `0x0114`가 활성(`!= 0x00`)인 동안 세션 종료까지 영구 양보하도록 보강 *(HUD 길안내 TBT `0x0115`/`0x0123`/`0x0506`/`0x049B`는 100% 그대로 유지)*.
  * **순정 내비 음성 안내 조절 메뉴 추가 (`dh-ui.py`)**: 순정 `BIN/AppNavi` + `librpmclient.so` 역어셈블로 확정된 **정확한 순정 MICOM 경로(`ProcessAudioControlMessage 0x0113` · `mode=0x02` 음성안내 / `mode=0x70` 알림·믹스, `0~45` 범위, `0x0211` 실시간 읽기 동기화)**를 그대로 사용하는 우측 상단 **`[NAV VOL]`** 버튼 + 팝업 조절 메뉴 추가 *(8초 자동 닫힘, 바깥 터치 시 오입력 없이 닫힘, `AppCamera` 후진 진입 시 즉시 언맵, `disable-vol-menu`로 숨김 가능)*.

* **기능 확장 릴리즈 (`R1.1.0` · 2018 G80 순정 이식 [`emrdole-kr`](https://github.com/emrdole-kr/genesis-dh-g80-gcs-aa) 참고 · Codex `gpt-6-astra xhigh` · Claude `opus` 2회 교차검증 완료)**:
  * **순정 Intel EMGD HW H.264 가속(`MixVideoDecoderH264 ! MixVideoSink`) 프로브 수정 및 opt-in 지원 (`run-aahu.sh`, `aa-video.sh`, `cp-video.sh`, `run-dhcp.sh`, `aahu.c`, `dhcp.c`, `dh-ui.py`)**: 기존 `mixvideoplugin` 오타 프로브를 `MixVideoDecoderH264`/`MixVideoSink` 개별 조회로 바로잡고, SD `AA_INSTALL`·`CP_INSTALL`의 `enable-mixvideo` 파일(또는 `AAHU_MIXVIDEO=1` / `DHCP_MIXVIDEO=1`)로 순정 VPU 하드웨어 가속을 시험할 수 있게 추가. 비의도 종료·크래시·3초 정지 시 해당 부팅 동안 자동 블랙리스트(`/tmp/{aa,cp}-mixvideo-failed`) 후 `dh-h264dec`로 즉시 폴백(정상 숨김/후방카메라 종료는 오차단 없음).
  * **HUD 길안내 확장 & 상태 머신 고도화 (`aa-hud.py`, `aahu.c`, `dhcp.c`)**: 목적지 남은 거리·시간·실시간 순정 나침반(`CAN 0x0506`), 목적지명(`CAN-TP 0x049B F4`, 1.5초 재확인·15초 유지·BMP 안전 인코딩), 300m 이하 정밀 카운트다운 게이지(300m 초과 시 OFF로 310→300m 튐 제거), 순정 경로탐색(`0x0115=0x09`) 20초 일시정지 및 중도 수신 최신 턴 즉시 복원, `status 0` 400ms INACTIVE 디바운스(중도 도착 `mturn` 버퍼링 포함), CarPlay ETA 단독 갱신 시 `0m`/구 거리 오송신 차단(`hn.dist_valid`).
  * **계기판 iPod 미디어 표시 & 정확한 KS X 1001 2,350자 필터 (`aahu.c`, `dhcp.c`, `aa-hud.py`)**: AA `MediaPlaybackStatusService(CH 9)`와 CarPlay 미디어 JSON(`MediaPlayStatus`·별칭 키 포함)을 계기판 iPod 채널(`CAN 0x0114` + `CAN-TP 0x048F`)로 출력. 비례폭 마키 스크롤, Python `euc_kr` 2바이트 길이 검증으로 **정확한 KS X 1001 2,350자 한글만 통과**(미지원 음절·이모지·한자 깨짐 방지), 순정 라디오/BT `0x0114` 감지 시 30초 자동 양보 및 양보 종료 후 짧은/긴 제목 자동 복구, 60초 일시정지 자동 해제(`disable-cluster-media` 지원).
  * **AA · CarPlay 화면 배율 `DPI 180` 통일 & HUD 제한속도 아이콘 독립 스위치 (`aahu.c`, `run-dhcp.sh`, `dhcp.conf.example`, `dh-ui.py`)**: 기본 화면 배율을 `DPI 180`으로 통일하고, AA·CarPlay HUD 길안내는 유지하면서 순정 제한속도·단속 아이콘(`0x01E5`)만 계속 표시할 수 있는 독립 스위치 `disable-hud-speed-hide` 추가(세션 중 생성 시 즉시 복원).

* **안정화 릴리즈 (`R1.0.1` · Codex `gpt-6-astra xhigh` · Claude 구현 전/후 2회 교차검증 완료)**:
  * **안전주행 경고음 무음 해결 — root 비동기 ALSA `Line-Out` 자동 복구 (`aa-mix.py`)**: `DHCP_NAVI_MUTE=1` 상태에서 순정 `AppNavi`/`AppVR`가 하드웨어 `Line-Out Playback Switch(numid=3)`를 `off,off`로 끄면서 안전주행 중 과속방지음 등 짧은 알림음이 들리지 않던 문제를 해결. D-Bus 세션 합류(`uid 500`) 전에 root 비동기 헬퍼를 포크해 `0x70 ON` 전송 직후(`<0.07ms` 무지연) 및 활성 중 2초마다 `numid=3`을 자동 복구(`rc == 0` 검증 포함).
  * **AA · CarPlay 화면 배율 `DPI 160` 통일 (`aahu.c`, `run-aahu.sh`, `run-dhcp.sh`, `dhcp.conf.example`)**: Android Auto 기본 720p DPI(`140 → 160`, `AAHU_DPI` 80~320 설정 지원)와 CarPlay 기본 `DHCP_DPI`(`100 → 160`)를 160으로 통일.
  * **Atom 2-HT `CPU 0` 동일 코어 고정으로 CarPlay/AA FPS 개선 (`dh-ui.py`, `start-aa.sh`, `start-cp.sh`, `AppUpgrade`)**: `AppNavi`(`nice +10`)와 `dh-h264dec`(`nice 0`)를 모두 `CPU 0`에 고정해 Atom 2-HT에서 디코더가 `CPU 0`을 우선 점유하고 `Xorg`/USB는 `CPU 1`을 사용하도록 개선(`SIGSTOP` 없음, 복귀·크래시 시 원래 CPU 마스크 및 `taskset` 미설치 환경 Python `sched_setaffinity` 복원, `disable-cpu-pin`으로 비활성화 가능).
  * **핸들 음성버튼(`key 59`) 직접 연결 & 비화면전환 키(65) FPS 드롭 제거 (`dh-ui.py`)**: 실차 로그로 확정된 `event1 code=59`를 즉시 Siri(`c 5`) / Gemini(`KEYCODE_SEARCH 84`)로 라우팅하고, 직후 배경 `AppNavi` 복귀만 1회 흡수(`AppBtPhone`·라디오·홈·후방카메라 절대 미흡수, `_vr_lock` 동기화 및 12초 만료 가드). 키 65 등 비화면전환 키로 `AppNavi`가 5초간 풀리던 동작 제거.
  * **마이크 프로브 보정 & D-Bus `0x018B` 진단 추가 (`aa-mic.sh`, `cp-mic.sh`, `dh-ui.py`)**: 잘못된 `--buffer-size` 제거, 폴백을 `STEREO_L:16000:plughw:1,0,3`으로 보정, 프로브 중 `arecord` stderr 대량 출력 동시 드레인(파이프 멈춤 방지), `p=4096` 비교 진단 및 `com.lge.car.micom.dtc` `0x018B`/`0x8377` 감시 추가.

* **정식 릴리즈 (`R1.0.0` · Carbon High · Claude · Codex `gpt-6-astra xhigh` 3중 전수검증 완료)**:
  * **`AppNavi` 크래시/중복 실행 원천 차단 — 무-시그널 `nice +10` 스레드별 CPU 양보 (`dh-ui.py`, `start-aa.sh`, `start-cp.sh`, `AppUpgrade`)**: 순정 `BIN/APPNAVI` 역어셈블로 `SIGCONT(18)`가 크래시 핸들러(`afw id=3225`)를 발동해 `AppNavi`를 중복 재시작·화면 탈취시키던 원인을 규명하고 `SIGSTOP`/`SIGCONT`를 전면 폐기. 대신 `libc.setpriority(0, tid, 10)`으로 모든 `AppNavi` 스레드 우선순위만 낮춰 `dh-h264dec`(`nice 0`)에 >90% CPU를 보장하면서 스마트 크루즈(SCC) 1Hz 도로정보와 `Xorg`/`AppCamera` 반응성을 유지하며, 화면 복귀·종료·크래시 시 스레드별 원래 `nice`를 정확히 복원(`/tmp/dh-navi-throttled`).
  * **실차 720p 무드롭 검증 완료 (`aa-video.sh`, `cp-video.sh`, `dh-ui.py`)**: 실차 주행에서 **Android Auto 720p 20~30 FPS (0 drops)**, **CarPlay 720p 19.3~20.0 FPS 고정 (0 drops · 연결 후 0.3초 자동 전환)** 검증 완료. 디코더는 `nice 0` 유지로 `Xorg`/USB 수신 스레드 기아를 방지.
  * **차량 I2S 마이크 클럭 제어 안전성 전면 강화 (`aa-mic.sh`, `cp-mic.sh`, `run-dhcp.sh`)**: `libDHAVN_gpioCtl` `0x741b`/`0x741c` 클럭 제어 전체를 `try/finally`로 보호하고 종료 시 **`6.8ms` 내 `0x741c` 원복**(상위 `200ms SIGKILL` 예산 내 30배 여유), 순정 통화/VR의 `card 1`(`pcmC1D0c`/`pcmC1D0p`) 점유 실시간 감지·즉시 양보, 역위상(`R=-L`) 소거 가드, 무제한 `/tmp` 에러 파일 제거(메모리 80줄 실시간 필터), BT 직결 모드(`DHCP_BT_AUDIO=1`) 부팅 프로브 완전 차단 및 기본 `DHCP_MIC_OWNER=phone` 유지.
  * **버전 자동 업그레이드 하위 호환 (`start-aa.sh`, `start-cp.sh`, `VERSION`)**: `R1.0.0 (v8.0)` 표기 및 `R<maj>.<min>.<pat>` 파서 추가로 기존 `v7.8~v7.10` 차량에서도 부팅 자동 동기화가 정상 동작하며 구버전 SD로의 다운그레이드를 차단.
  * **마이크·VR D-Bus 진단 보강 (`dh-ui.py`)**: `com.lge.car.micom.system` `LgeDBus_SetPhoneMicControl` 호출 및 VR 키 진단 전용 버킷 추가.

* **순정 내비 안내 겹침 방지 · 아이폰 마이크 · CarPlay HUD (`v7.10`, 실차 확인 대기)**:
  * **AA·CarPlay 화면 중 순정 내비 음성 차단 (`aahu.c`, `dhcp.c`)**: AA 또는 CarPlay 화면이 떠 있는 동안 소리 장치(`plughw:0,0`)를 믹스 OFF 상태로 유지해 순정 내비 음성이 끼어들거나 AA 안내가 `-EBUSY`로 누락되는 문제를 방지. 순정 화면·후방카메라로 나가면 즉시 해제(`awr_wake` `<5ms` 즉시 반응), 순정 음악/타 앱이 먼저 잡고 있으면 빼앗지 않음. 끄려면 CarPlay는 `dhcp.conf`에 `DHCP_NAVI_MUTE=0`, AA는 `AA_INSTALL`에 빈 파일 `disable-navi-mute`.
  * **CarPlay 저지연 디코더 옵션 정리 (`cp-video.sh`)**: `v7.9` 실차 로그에서 CarPlay 스트림이 `nonref=0`으로 확인되어 무의미했던 `-l nonref`를 저지연 1스레드 기본(`-t 1 -l default`)으로 정리(`DHCP_DEC_OPTS`로 옵션 변경 가능).
  * **HUD의 순정 제한속도·단속 아이콘 숨김 (`dh-ui.py`, `aa-hud.py`)**: CarPlay·Android Auto 화면이 떠 있는 동안 순정 내비의 `0x01E5`(80·100·30 등) 아이콘을 "단속 없음" 신호로 지우고, 순정 화면으로 나가면 최신 아이콘을 되돌림(AA·CarPlay 중 일반 DIS 버튼 입력 시 오해제 방지, `CP_INSTALL/disable-hud` 독립 지원). AA·CarPlay 규격에는 제한속도 항목이 없어 휴대폰 값으로 대신 표시할 수는 없음.
  * **AA·CarPlay 화면 중 순정 내비(`AppNavi`) 자동 일시정지 & `dh-ui.py` X11 CPU 대폭 절감 (`dh-ui.py`, `start-cp.sh`)**: AA 또는 CarPlay가 표시되는 동안 백그라운드 `AppNavi`(실측 ~39% CPU·500MB RAM)를 자동 `SIGSTOP` 정지하고, 순정 화면 전환·후방카메라(`AppCamera`)·종료 시 즉시 `SIGCONT` 복구(스마트 크루즈 내비 연동을 유지하려면 `AA_INSTALL` 또는 `CP_INSTALL`에 빈 파일 `disable-navi-pause` 추가). 아울러 `dh-ui.py` X11 폴링 부하를 이벤트 드리븐으로 대폭 절감(`17~22% → <3%`).
  * **CarPlay 연결 시 AA 동일 자동 전환 · AA 화면 깜빡임 제거 · CarPlay DPI 보강 (`dh-ui.py`, `aahu.c`, `dhcp.c`)**: CarPlay 무선 연결(`phone plugged`·`phase 8`) 시 AA와 동일하게 자동 화면 전환, AA·CarPlay 비디오 큐 확대(`6 → 12`슬롯) 및 AA `VideoFocus` 펄스 지연(`1초 → 4.5초`)으로 삼성 폰 `ch3 stop/start` 화면 깜빡임 차단, CarPlay `screen_dpi`를 `Open` 전·후 + `boxSettings` JSON(`"dpi"`)에 함께 전송.
  * **순정 `AppVR` 마이크 경로(`plug:vr_chan`) 우선 탐색 & `plughw:1,0,3` 노이즈 오판 차단 (`aa-mic.sh`, `cp-mic.sh`)**: 실차 `AppVR` 분석으로 확인된 `plug:vr_chan`을 1순위 프로브에 추가하고, CPU 부하 시 `plughw:1,0,3`이 `S16_BE`로 오판되던 버그를 원천 차단.
  * **CarPlay 마이크를 아이폰 자체 마이크로 전환 & 캡처 점유 진단 보강 (`dhcp.c`, `dh-ui.py`)**: 차량 마이크 입력이 모두 무음이라 동글에 휴대폰 마이크 사용(명령 `21`)을 요청(차량 마이크로 되돌리려면 `dhcp.conf`에 `DHCP_MIC_OWNER=os`). 아울러 MeeGo 2.6.37 커널에서 빈 파일인 `/proc/asound/.../status` 대신 **`/proc/*/fd` 심볼릭 링크(`/dev/snd/pcmC*D*c`)** + 5초 저부하 스캔 + `amixer` 전체 컨트롤(`numid=1..11` 무절단 분할 출력)로 AA·CarPlay 양쪽에서 순정 통화/VR의 마이크 경로를 정확히 기록.
  * **CarPlay HUD 길 안내 (`dhcp.c`, `run-dhcp.sh`)**: 동글이 보내는 길 안내 정보를 AA와 같은 형식으로 바꿔, AA에서 쓰는 `aa-hud.py`를 그대로 사용(`AAHU_HUD_MODE=cp`). 동글과 내비 앱이 실제로 정보를 보내는지는 실차 확인 대기. 끄려면 `dhcp.conf`에 `DHCP_HUD=0`.
  * **CarPlay 화면 배율 `120 → 100 DPI` (`run-dhcp.sh`)**: 글자와 버튼이 작아지고 지도가 넓게 보임. `dhcp.conf`의 `DHCP_DPI`로 변경.
  * **CarPlay 소리 재시도 간격 단축 (`dhcp.c`)**: 최대 4초 → 1초.
  * **`dmesg` `Overlay2 Check failed` 가림 방지 & Xv 후보 포트 진단·선택 (`dh-h264dec.c`, `start-aa.sh`, `AppUpgrade`, `dh-ui.py`, `run-dhcp.sh`)**: EMGD 커널의 `Overlay2 Check failed` 반복 출력이 실제 USB·오디오·스토리지 `dmesg` 오류를 덮지 않도록 1줄 건수 요약(`count=N`)으로 분리하고, 모든 Xv 어댑터·후보 포트를 기록하며 `DHCP_XV_PORT`/`AAHU_XV_PORT`(`-p <port>`)로 2번째 후보 포트 전환 시험 지원(점유·미존재 시 기본 포트 자동 폴백).

* **실차 진단 보강판 (`v7.9`)** — 다음 주행 한 번으로 남은 원인을 가리기 위한 버전. 순정 음량을 바꾸는 명령(`0x0113`)은 보내지 않음:
  * **화면 볼륨 바 숨김 (`dh-ui.py`)**: `[ - | NAV | + ]` / `[ - | CP | + ]`를 기본으로 숨김. 안내음 크기는 순정 내비 설정의 음성안내·알림소리 음량으로 조절(AA에 즉시 반영됨을 실차 확인). 저장된 증폭값은 유지하고 100% 미만이면 100%로 올림. `AA_INSTALL`/`CP_INSTALL` 폴더에 빈 파일 `show-volpill`을 넣으면 다시 표시.
  * **순정 디자인 아이콘 버튼 (`dh-ui.py`, `im-ui.py`)**: 상단 `Android Auto`/`CarPlay`/`iPhone Mirror` 버튼을 순정 홈 버튼과 같은 크기·색·모서리의 은색 아이콘 버튼으로 교체(`152,8` `135x76`). 그리기에 실패하면 기존 글자 버튼으로 표시.
  * **순정 음량 읽기 전용 기록 (`dh-ui.py`)**: 순정이 음량을 바꿀 때마다 `0x0211`(Ask Volume Info) 전체 응답(실차 52바이트 확인)을 읽어 바뀐 위치를 기록.
  * **핸들 음성버튼 신호 기록 수정 (`dh-ui.py`)**: `LgeDBus_EventFrontSpecialKey`를 실제 소속인 `micom.system`으로 구독(`v7.8`은 `micom.sysinfo`라 수신 불가), 순정 앱 이벤트(`ReceiveEvent`)와 새로 뜬 창 이름도 횟수를 제한해 기록.
  * **안내 누락 순간의 소리 장치 점유자 기록 (`aahu.c`, `dhcp.c`)**: 재생 실패·안내 폐기 시점에 `pcmC0D0p`를 잡고 있는 프로그램을 별도 스레드에서 기록(최소 5초 간격).
  * **디코더 `-l nonref` + 계측 (`dh-h264dec.c`)**: 비참조 프레임만 루프필터를 생략(화질 영향 없음), 비참조 비율과 프레임당 슬라이스 수를 통계에 추가. 비참조 프레임이 없으면 속도 효과도 없음.
  * **CarPlay HUD 실험 스위치 (`dhcp.c`, 기본 꺼짐)**: `dhcp.conf`의 `DHCP_DASHINFO=5`로 동글에 길안내 정보를 요청. 동글에 저장되는 값이므로 되돌리려면 `1`로 한 번 연결.
  * **진단 파일 분리**: 위 기록은 `bus-diag.log`에 따로 저장하고 SD `DH_LOGS`로 전체 복사, `Collect-Logs.cmd`에도 포함.

* **실차 로그 3중 포렌식(Codex Astra 6.3 · Carbon · Opus 5.6) 10종 수정 (`v7.8`)**:
  * **CarPlay 화면 복귀·우선순위 수정 (`dhcp.c`, `dh-ui.py`)**: CarLinkit `VideoFocus` 명령 `500`(화면 회수)↔`501`(화면 부여) 반전 버그 수정 — 화면 복귀 시 `501`+`12(C_FRAME)` 송신 및 복귀 실패 시 `1.5 → 3 → 6초` 간격 재요청, 숨김 시 `500` 미송신으로 20초 USB 끊김 차단, `phone plugged` 및 3초 복구 자동 화면 우선순위 적용(AA와 동일).
  * **CarPlay 고해상도 DPI 120 & 20 FPS 안정화 (`dhcp.c`, `run-dhcp.sh`, `dhcp.conf.example`)**: CarPlay 화면 밀도를 `160 → 120 DPI`(`-p` 옵션 지원)로 개선해 지도·글자 표시 영역을 AA 수준으로 선명하게 확장, 동글 요청 `20 FPS`로 53% 큐 드롭 제거.
  * **네이티브 디코더 FPS 급락 수정 (`dh-h264dec.c`)**: `v7.7` 페이서(`24→12 FPS`)의 비트 주파수 반감으로 AA `8.8 FPS`·CarPlay `4.8 FPS`까지 떨어지던 버그 수정 — **`30 → 24 → 20 FPS` 고속 티어 + 8ms 페이싱 허용치**로 EMGD Overlay2 보호를 유지하면서 `20~25 FPS`를 목표로 조정.
  * **AA 안내음성 시작부 버벅임(씹힘) & 순정 무음 해제 (`aahu.c`, `aa-voice.sh`, `cp-audio.sh`, `aa-mix.py`)**: 첫 음절 직후 2배속 제로-스터핑 버그 제거, `audio focus 3->1` 1.5초 사전 예열 + 유휴 종료 `2초 → 3초` + `EBUSY` 인내 `3.5초`, 순정 `AppNavi`가 끈 ALSA `Line-Out Playback Switch`(`numid=3`) 자동 언뮤트 + `0x0113` 순정 내비 볼륨 패시브 진단 추가.
  * **AA·CarPlay 통합 내장 마이크 노이즈 차단 & 48kHz 대응 (`aa-mic.sh`, `cp-mic.sh`)**: `plughw:1,0,3`의 3배속 디지털 풀스케일 노이즈(`rms=20852`) 오선정 차단(`nbytes`/`rms` 필터링), `ml26124` 48kHz 자동 프로브 및 3:1 실시간 다운샘플러 추가, `arecord --dump-hw-params`·캡처 점유 프로세스 진단 기록.
  * **iMirror `v1.4` 스트림 복구 · DIS 흡수 확장 · SD 다운그레이드 방지 (`imirror.c`, `im-ui.py`, `dh-ui.py`, `start-*.sh`)**: `0x52` 후 `600ms` 안정화·중복 `StartSession` 제거·강제 `SET_CONFIGURATION(5)`로 `CMIO timeout` 해결, `im-ui.py` 종료 스레드 정리, `dh-ui.py` `in_bytes ]` 파서/VR D-Bus 진단/`_alsa_snap` `/proc/*/fd` 보강/DIS 배경창 흡수 확장, 구버전 SD 자동 다운그레이드 차단.

* **CarPlay 독립 볼륨 바 · AUX 동시 오디오 · BT 무-메아리 차단 · 마이크 5종 버그 수정 (`v7.7`)**:
  * **CarPlay 화면 독립 볼륨 바 `[ - | CP 15 | + ]` & 16-bit SW PCM 게인 (`dhcp.c`, `dh-ui.py`)**: 순정 `plughw:0,0` + `0x70` 오버레이 출력 시 화면 우측 상단 컴팩트 볼륨 바(`0~30`, `/rw_data/dhcp/cp-vol` 별도 저장, `-2dB`/스텝 로그 커브 + 상향 클리핑 포화)로 즉시 음량 조절·음소거 가능. **`v=0` 음소거 시 `aplay` 종료 + `0x70` 믹스 즉시 해제**로 AUX/라디오 감쇠 방지.
  * **AUX + CarPlay 동시 출력 강화 & 메인 소스 감시 (`dhcp.c`, `aa-mix.py`, `CP_INSTALL/install.sh`)**: 무음(all-zero) PCM은 유휴 타이머를 연장하지 않아 일시정지 시 `0x70` 자동 해제(AUX 원복), 믹스 ON 직후 `220ms` 무음 선행으로 첫 음절 잘림 제거, `aa-mix.py`에 `0x0110` 메인 오디오 소스 패시브 로거 추가 및 `CP_INSTALL` 단독 설치 번들에 `aa-mix.py` 포함.
  * **BT 직결 모드(`DHCP_BT_AUDIO=1`) C-레벨 무-메아리·무-경합 강제 (`dhcp.c`, `run-dhcp.sh`, `dh-ui.py`)**: `-B` 모드 시 `dhcp.c` 내부에서 로컬 `aplay` 큐잉·`0x70` 믹스·`cp-mic.sh` 실행을 전면 차단(차량 순정 물리 노브·핸들 버튼·HFP 마이크 단독 사용, 잔여 USB PCM 억제 카운터 로깅, 중복 `c 22` 정리, 플로팅 바 자동 숨김).
  * **CarPlay 마이크 인식 5종 버그 수정 & 실시간 진단 (`dhcp.c`, `cp-mic.sh`)**: `mic_worker()` 조기 종료 시 `mic_active` 미해제·재시작 불가 버그 수정, `C_STARTREC(1)`/`C_STOPREC(2)` 및 `AC_IN_CONFIG(3)` 처리, **32ms 고정 청크(1024B)** 전송, **`peak=`/`rms=`/`zero=`/`first_ms=` 영구 진단 로그(`/rw_data/dhcp/mic-diag.log`)** 추가, `cp-mic.sh` `IEC958` 컨트롤명 검증·폴백 `trap` 복원·불필요한 `card 0` 게인 변경 제거.

* **CarPlay (`dhcp`) 네이티브 디코더 · 온디맨드 오디오 · DIS 조그/Siri · 마이크 자동 선택 전면 고도화 (`v7.6`)**:
  * **CarPlay 네이티브 H.264 디코더 (`dh-h264dec`) & 비동기 비디오 스레드 (`dhcp.c`, `cp-video.sh`)**: AA/iMirror와 동일한 FFmpeg 4.4.9 SSSE3 네이티브 XvShm 디코더 + 동적 FPS 페이서 적용(실패 시 `gst-launch` 자동 폴백, `rc=31` 일시 재시작 오-블랙리스트 방지), 3슬롯 비동기 비디오 쓰기 스레드(`vwr_thread`) + 전용 제어 송신 스레드(`ctrl_tx_thread`)로 USB RX·`AppCamera` 감시 블로킹 완전 제거, IDR/SPS+PPS 캐시 및 손실 시 즉시 키프레임 재요청.
  * **CarPlay 온디맨드 오디오 & `0x70` 믹스 연동 (`dhcp.c`, `cp-audio.sh`, `run-dhcp.sh`)**: 상시 `plughw:0,0` 점유를 유휴 2초 자동 해제로 전환(순정 `AppNavi`/오디오 침묵 충돌 방지), 스트림 타입별 비트마스크(`OUT/MEDIA/NAVI/ALERT`) 및 350ms 드레인 가드로 내비/Siri 음성 잘림 방지, `aa-mix.py` 사전 예열·파이프 복구·`-EBUSY` 지수 백오프 적용.
  * **CarPlay DIS 조그다이얼(`XGrabKey`) & 핸들 음성버튼 Siri 연동 (`dh-ui.py`, `dhcp.c`)**: CarPlay 화면에서도 DIS 6키 `XGrabKey`로 순정 라디오/재생 오작동 차단, 조그 회전(`c 100/101`)·클릭(`c 104/105`)·뒤로(`c 106`)·핸들 음성버튼(`AppVR` 가로채기 → `c 5` Siri) 완전 지원, 종료/후방카메라/3초 grace 시 즉시 언그랩.
  * **CarPlay 내장 마이크 8경로 자동 선택 & 3중 AI 교차검증 (`cp-mic.sh`, `aa-mic.sh`, `run-dhcp.sh`, `build.sh`)**: `/tmp/aa-mic-best-dev` 공유 및 자동 폴백, Siri↔통화 핸드오프 소유권 분리, `cleanup_mic` `IEC958` 원복 보호, Claude Sonnet 구현 후 Codex Astra 6.3 (`xhigh`) · Gemini Carbon (`High`) · Claude Opus 5.6 (`max`) 3중 전수검증 결함 전량 반영.

* **네이티브 H.264 디코더 · 동적 FPS 페이서 · 안정성 전면 고도화 & 아이폰 USB 미러링 (`v7.5`)**:
  * **최신 FFmpeg 4.4.9 SSSE3 네이티브 XvShm 디코더(`dh-h264dec`) 도입**: 2010년판 `gst-launch` / `ffdec_h264`를 대체하는 독립 i386 네이티브 디코더(Atom SSSE3+CMOV 최적화, SSE4/AVX 0개, SHM 누수 0개) 적용으로 **720p HD 선명도 유지** 및 실패 시 `gst-launch` 자동 폴백(일시 스트림 재시작 `rc=31` 오-블랙리스트 차단).
  * **동적 FPS 제한(`24 ↔ 20 ↔ 15 ↔ 12 FPS`) & Overlay2 깜빡임·먹통 방지 (`dh-h264dec.c`, `aahu.c`)**: 디코드 시간 EMA·Overlay2 혼잡도에 따라 FPS를 자동 조절하고 이른 프레임의 SHM 복사·출력을 생략해 Atom CPU/Xorg 부하를 절감. 모든 SHM 버퍼 완료 대기(`wait_overlay_idle`) + 비재귀 `Expose` + 세대-안전 `MediaAck` 백프레셔(`max_unacked=3`)로 4초 정지·`VideoFocus` 폭풍 차단.
  * **DIS 조그 클릭 시 라디오/재생 오작동 차단 & 후방카메라 최우선 안전 (`dh-ui.py`, `im-ui.py`)**: AA·iMirror 영상 표시 중 DIS 6키 `XGrabKey` 적용(키별 `BadAccess` 검증 + 모든 종료/후방카메라/3초 grace 경로에서 `XUngrabKeyboard` 즉시 해제), 모든 전체화면 창 `WM_CLASS` 매회 조회로 `AppCamera` 사각지대 제거.
  * **AA 안내음성 온디맨드 전환 & 내장 마이크 부팅 자동 프로브 (`aahu.c`, `aa-mix.py`, `aa-mic.sh`, `start-aa.sh`)**: `plughw:0,0` 유휴 2초 해제(순정 `AppNavi`/오디오 침묵 충돌 방지), `aa-mix.py` 반복 경보음 재어설션(0.35초) 및 에코 역전 수정, 부팅 1회 8경로 내장 마이크 자동 프로브(`IEC958 Capture Switch` 자동 원복·녹음 시 즉시 양보), 화면 전환·USB 드롭 시 실시간 ALSA 점유 진단 로그.
  * **동글 없는 아이폰 USB 화면 미러링 (`imirror v1.3`, 보기 전용)**: MFi 동글 없이 USB 직결 → 내장 usbmux v2 + lockdownd 페어링(차량별 RSA-2048 인증서 저장) → CoreMedia CMIO(Valeria) 720p H.264 미러링, 동적 USB 설정 전환·롤링 12초 마일스톤 타임아웃·상태바 X11 충돌 제거·후방카메라 즉시 양보.

* **실차 로그 7종 전면 개선 & 3중 AI(Carbon + Astra 6.3 xhigh + Opus 5.6 max) 전수검증 반영 (`v7.4`)**:
  * **HUD 톨게이트/`10원` 고정 버그 100% 해결 (`aa-hud.py`)**: `BIN/APPNAVI` 역어셈블로 확정된 `0x0123 Byte 3=0x40`(톨게이트 요금 화면 강제 트리거) 제거 → 순정 일반 TBT 포맷(`00 00 00 00 FF FF 0F <bar>`) 적용 + `hud.log` 256KB `EACCES` 0바이트 초기화 방지(32KB 꼬리 보존).
  * **안내음성 끊김·반복재생 해소 & AA 최우선 (`aahu.c`, `aa-voice.sh`, `aa-mix.py`)**: 매 문장 `aplay` 재실행 방식 → AA 세션 동안 `plughw:0,0`을 단일 파이프로 유지하는 **AA 우선 상시 PCM 스트리머** 도입(`FIONREAD ≤ 40ms` 배압 제어로 문장 끝 잘림·볼륨 반응 지연 제거, 부분 패킷 제로패딩 제거, `0x70` 믹스 OFF 세대 원자적 보호 + 30초 만료 해제).
  * **AA 독립 내비 볼륨 컨트롤 (`dh-ui.py`, `aahu.c`)**: AA 화면 우측 상단 플로팅 바 **`[ - | NAV 15 | + ]`** 추가(순정 앰프·AUX·BT·순정 내비 볼륨은 일체 건드리지 않고 실시간 16-bit SW 게인 `0~200%` + 우측 세로 주황 `NAVI` OSD 연동) + `src=2` 메인 볼륨 오표기 및 2-int `EventMessage` 버그 수정.
  * **프레임 B→A 자동 폴백 (`aahu.c`, `aa-video.sh`, `run-aahu.sh`)**: **Mode B**(`720p vaapidecode ! vaapidownload ! xvimagesink`) 우선 시도 → 실패·3초 스톨·15초 저프레임(`<23fps` 배압) 시 자동으로 **Mode A**(`800×480@30` + `xvimagesink force-aspect-ratio=false` EMGD HW 업스케일 + 터치 좌표 자동 스케일링) 즉시 재협상 및 `/rw_data/aahu/auto-480p` 영구 저장 + 후방카메라(`AppCamera`) 진입 시 MSVDX 디코더 즉시 해제.
  * **DIS 조그다이얼 & 핸들 음성버튼 연동 (`dh-ui.py`, `aahu.c`)**: 조그 좌·우(`r -1/+1`), 클릭(`DPAD_CENTER=23`), 뒤로가기(`BACK=4`), 홈(안전 탈출, 1.8초 배경 순정창 오작동 흡수), 핸들 음성버튼(`AppVR` 가로채기 → `KEYCODE_SEARCH=84` + `AppVR` 자동 종료 시 AA 유지).
  * **내장 마이크 폴백 & 영구 진단 (`aa-mic.sh`, `aahu.c`, `AppUpgrade`)**: `plughw:0,0` 실패 시 `plughw:1,0`(`ml7213i2s`) 자동 폴백, `/rw_data/aahu/mic-diag.log` 영구 기록, 부팅 시 `amixer -c 0/-c 1` 전체 덤프, `HOME` 자동 재진입 함정 제거, 부팅 직후 `LgeDBus_AskLcdSetInfoValue` 동기 조회로 야간모드 즉시 반영, 주행 중 `/navi` 강제 RW 리마운트 차단(순정 지도 SD 보호) + `AppUpgrade` 후방카메라 배너 양보.

* **실차 로그 포렌식 반영 (`v7.3`)**: TMAP 도로명 교대 송신 시 HUD 잔여거리 막대 100% 리셋 완전 수정(실차 102개 샘플 리플레이 0건 검증) + 밀린 거리 최신 1건 병합 + 정차 중 순정 해제 개선, 순정 내비(`0x70`) ↔ AA 믹스 충돌 차단 + 안내 시작 `250ms` 무음 선행(Micom 221ms ON 지연 흡수 → 첫 음절 잘림 제거), `AppUpgrade` SD 읽기 오류 시 허위 초록 성공 배너 차단, `start-aa.sh` MMC/FAT/IO 커널 오류 분리 보존 및 비필터 상위 CPU(`Xorg` 등) 진단 추가.

* **설치·안전성**: 순정 서명 펌웨어 무변조 설치, 원클릭 SD 패처(`Patch-SD.cmd`)·순정 복원·MD5 자동 검증, 설치 완료 4초 초록 배너, 부팅 시 SD 자동 동기화, `Collect-Logs.cmd` 원클릭 로그 수집기(시리얼 자동 마스킹) 추가.
* **연결 안정화**: Linux 2.6.37 USB 단일 URB(`16KB`) 패치로 반복 끊김(`-121`/`-99`) 해결, 삼성 폰 40초 워치독 자동 해제, 실경과시간 `11초` USB 디바운스, CarPlay 깨진 비디오 싱크 자동 복구(`C_FRAME`).
* **화면·FPS·터치 최적화**: Intel EMGD 상단 핑크 깨짐 해소(`xvimagesink sync=false qos=false`), AA 720p `30 FPS`·`max_unacked=3`·H.264 AUD 즉시 플러시·`ffdec_h264 max-threads=2` 자동 감지·5초 주기 실측 FPS 계측 로그, CarPlay `30 FPS` 상향, 8ms 드래그 코얼레싱 + **2핑거 핀치 줌(멀티터치)** + 듀얼 디스플레이 앞좌석 터치 보정.
* **순정 HUD 실시간 연동**: 제네시스 DH `0x0115`/`0x0123`/`0x049B` 규격 역분석 완료 — 좌·우회전/유턴/회전교차로(`30~46`)/진출입 화살표, 잔여거리·카운트다운 막대, 도로명 표시, 순정 내비 자동 양보 및 180초 신호대기 깜빡임 억제 *(ADAS/SCC CAN 송신 전면 차단)*.
* **차량 통합 UX**: 후방카메라(`AppCamera`) 최우선 전환 및 후진 종료 `0.6초` 후 자동 복귀, AA 메인화면 자동 복귀(`[HOME]`/`[MEDIA]`/`[SETUP]` 정상 동작), 헤드라이트/터널 연동 **자동 주·야간 다크모드**, 우측 세로 대형 볼륨 OSD(`VOL`/`NAVI`/`MUTED`) + 워처 자동 복구.
* **내비 안내음성 & 마이크**: `aa-mix.py` 사전 예열(첫 음절 잘림 제거) + 비동기 드레인·150ms 테일 홀드(음성 종료 시 영상 2초 멈춤 제거) + 내비 음성 알림음 선점, Gemini/Siri 온디맨드 마이크(`32ms` 저지연 청크 + 부팅 1회 `amixer` 캐시).
* **다중 AI 교차검증**: Gemini Carbon · Codex (`gpt-6.3-astra xhigh`) · Claude (`opus-5-6`, `fable-5-2`) 반복 전수검사 및 결함·보안 수정 완료.

---

## 🚀 앞으로 개선할 내용 (로드맵)

> 여러분이 올려주시는 **`Collect-Logs.cmd` 차량 로그**를 바탕으로 우선순위를 정합니다. `R1.0.0`에서는 720p 무드롭(AA 20~30 FPS · CarPlay 19.3~20.0 FPS), CarPlay 자동 전환, `AppNavi nice +10` 안정화가 완료되었으며, 아래 항목을 후속 릴리즈(`R1.1.0+`)에서 이어서 개선합니다.

| 순서 | 개선할 것 | 지금 상태 | 다음 단계 |
|---|---|---|---|
| **1** | **차량 내장 마이크 완성 (AA Gemini · CarPlay Siri)** | `R1.0.0`에서 I2S 클럭(`0x741b`/`0x741c`) 안전 제어 완료; BT 직결 모드(`DHCP_BT_AUDIO=1`)는 순정 HFP 마이크 사용 가능 | 순정 `UIStateManagerDaemon` 루프 마이크 아날로그 스위치 제어(`LgeDBus_SetPhoneMicControl` 등) 분석 후 AA/CP 내장 마이크 완전 개통 |
| **2** | **안내 중 노브로 안내음 크기 조절** (Android Auto·CarPlay 공통) | 현재는 순정 내비 설정 음량과 연동되며 노브는 메인 음량만 조절 | `0x0211` 52바이트 응답 diff 확정 후 안내 중에만 노브로 순정 내비 음량 조절 |
| **3** | **핸들 음성버튼으로 Gemini·Siri 부르기** | 순정 음성인식이 열림 (`micom.system` + `afw.iface` 진단 적용) | 버튼 입력 로그 기반 Gemini·Siri 직접 트리거 연결 |
| **4** | **CarPlay 길 안내 HUD & DPI (동글 펌웨어)** | `R1.0.0` 구현 완료 (`DHCP_DASHINFO=7`, `DHCP_DPI=100`); 2022.04 구형 동글은 미지원 | 2023+ 동글 펌웨어 실차 로그 기반 미세 보정 |
| **5** | **CarPlay 두 손가락 확대, 나머지 순정 버튼, HUD 특수 아이콘** | 기본 회전·유턴·회전교차로 지원 | 1~4번 완료 후 순차 확장 |

---

## 📋 실차 로그 수집 오류 및 `v7.4` 개선 상세 내역 (초기 7가지 확인사항)

> ℹ️ 아래 표는 초기 `v7.4` 실차 로그 개선 기록입니다. 이후 `v7.5~v7.10`에서 영상은 네이티브 `dh-h264dec` 720p 디코더로, 볼륨은 순정 내비 음량 연동(화면 볼륨 바 기본 숨김)으로, 오디오는 `AAHU_NAVI_MUTE`/`DHCP_NAVI_MUTE` 가드로 한 단계 더 고도화되었습니다.

| # | 실차 증상 / 확인 항목 | 로그·바이너리 확정 원인 | `v7.4` 개선 내용 | 상태 |
|---|---|---|---|---|
| **1** | **HUD 톨게이트·`10원` 화면 고정** | `BIN/APPNAVI` 역어셈블 확정: `aa-hud.py`가 `0x0123 Byte 3=0x40`(톨게이트 요금 모드 ON) + `meters//10`(`14m → 10원`)을 매번 송신. `hud.log` 256KB 초과 시 `EACCES`로 0바이트 초기화됨. | `0x0123`을 순정 일반 TBT 포맷 **`00 00 00 00 FF FF 0F <bar>`** 으로 수정(114개 프레임 테스트 통과). `hud.log` 32KB 꼬리 보존 + 루트 로테이션 추가. | **해결 완료** |
| **2** | **안내 음성 끊김·반복 재생 / AA 음성 최우선** | 매 문장마다 `aplay`를 재실행해 `plughw:0,0` 단일 재생 채널에서 순정 `AppNavi`와 충돌(`-EBUSY`·DMA 반복) 및 문장 끝 잘림 발생. | **AA 우선 상시 PCM 스트리머** 도입(AA 세션 동안 `plughw:0,0` 단일 파이프 유지, 유휴 시 0dB 무음). `FIONREAD ≤ 40ms` 배압 제어 + 부분 패킷 제로패딩 제거 + 파이프 배수 후 440ms 테일 홀드 + `mix_set_off_if_gen` 원자적 보호. | **해결 완료** |
| **3** | **내비 볼륨 조절 불가 (노브·핸들이 앰프만 조작)** | 물리 노브·핸들 볼륨은 `src=2`(메인 앰프/AUX/BT)만 제어. `mix=1`일 때 `src=2`를 `NAVI`로 오표기하고 `EventMessage` 2-int 오파싱 발생. | AA 화면 우측 상단에 독립 플로팅 바 **`[ - \| NAV 15 \| + ]`** 추가(순정 앰프·AUX·BT·순정 내비 볼륨 일체 무변경, 실시간 16-bit SW PCM 게인 `0~200%` + 우측 세로 주황 `NAVI` OSD 연동). `src=2 → VOL` 고정 및 3-int 가드 수정. | **해결 완료** |
| **4** | **프레임 저하 (`14~20 FPS`) / B→A 자동 폴백** | Atom 단일 코어 `720p` SW 디코딩 병목 + USB RX 스레드 내 동기 파이프 쓰기 블로킹. | 비동기 비디오 쓰기 스레드(`VWR_SLOTS=3`) 분리. **Mode B**(`720p vaapidecode ! vaapidownload ! xvimagesink`) 우선 시도 → `<5초` 크래시·3초 스톨·15초 `<23fps` 배압 시 즉시 1회 재협상으로 **Mode A**(`800×480@30` + `force-aspect-ratio=false` EMGD HW 업스케일 + 터치 좌표 자동 스케일링) 전환 및 `/rw_data/aahu/auto-480p` 영구 저장. 후방카메라 진입 시 MSVDX 즉시 해제. | **해결 완료** |
| **5** | **DIS 조그다이얼 & 하드키 미연동** | 실차 `keyobs` 수집 확정: `event2 code=1 val=±1`(좌/우), `event1 code=82`(클릭), `36`(뒤로), `37`(홈). 클릭 시 1.1초 뒤 배경 순정창 오작동 확인. | 조그 좌/우(`r -1/+1`), 클릭(`DPAD_CENTER=23`), 뒤로(`BACK=4`), 홈(안전 탈출) 연동. `event1`/`event2` 비독점 안전 가드 + 클릭/뒤로 후 1.8초 배경 순정창 전환 흡수 + 키 릴리즈(`UP`) 보장. | **해결 완료** |
| **6** | **내장 마이크 미동작 & 핸들 음성버튼 순정 `AppVR` 열림** | 핸들 음성버튼이 순정 `AppVR`을 실행해 AA를 이탈시킴. 마이크 실패 원인이 `/tmp`에만 남아 재부팅 시 유실됨. | AA 활성 중 `AppVR`/`AppVoice` 가로채기 → `KEYCODE_SEARCH(84)`(Gemini) 전송 + 5~10초 뒤 `AppVR` 자동 종료 시 AA 유지. `plughw:0,0` 즉시 실패 시 `plughw:1,0`(`ml7213i2s`) 자동 폴백 + `/rw_data/aahu/mic-diag.log` 영구 기록 + 부팅 시 `amixer -c 0/-c 1` 덤프. | **1차 적용 (실차 로그 최종 확인)** |
| **7** | **홈 탈출 함정 / 야간모드 미반영 / 연결 지연 / SD 안전성** | `AppHomeMenu` 진입 시 자동 AA 재진입 함정; `LgeDBus_AskLcdSetInfoValue` 응답 폐기; AOA 1초 폴링·매번 `gst-inspect`; `/navi` 읽기전용 시 `op-latest.log` SD 미복사. | `AppHomeMenu` 자동 재진입 제거; `AskLcdSetInfoValue` 동기 조회로 부팅 즉시 주·야간 반영; 250ms 고속 AOA 폴링 + GStreamer 캐시 사전 워밍 + 대기 `25초`/펄스 `5.5초`; 주행 중 `/navi` 강제 RW 리마운트 차단(순정 지도 보호) 및 `AppUpgrade` 정차 시 `op-latest.log`·`mic-diag.log`·`/tmp/aa-*` 일괄 SD 복사. | **해결 완료** |
