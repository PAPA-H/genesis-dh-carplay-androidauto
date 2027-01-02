# Genesis DH 순정 블루링크(Bluelink) 3G 음영 경로 변경 완화

> **주의**: 이 기능(R1.4.1에서 추가)은 순정 `BIN/APPNAVI` 서명 바이너리(`AppNavi.sign`)를 **단 1바이트도 수정하지 않습니다.**
> R1.4.18부터 `main` 브랜치에도 포함되어 있습니다. 이 기능이 없는 이전 버전은 [R1.4.0 릴리즈](https://github.com/PAPA-H/genesis-dh-carplay-androidauto/releases/tag/R1.4.0)입니다.

---

## 1. 원인 분석 (`BIN/APPNAVI` 정적 역어셈블리 분석 결과, 실차 타이밍 검증 필요)

2015 제네시스 DH 순정 내비게이션 바이너리(`BIN/APPNAVI`)를 정적 역어셈블리 분석한 결과, 블루링크 경로가 주행 중 음영/이탈 상황에서 로컬 경로로 덮어써지는 구조적 원인은 아래 3가지로 추정됩니다.

| 항목 | `BIN/APPNAVI` 분석 주소 및 내용 | 기본 동작 | 영향 |
|---|---|---|---|
| **1. 센터 이탈 타임아웃 & 거리 임계값** | `0x0810513b` (`m_nUVOTimeOutForOffRoute` `+0x7670`, `m_nDistForCenterOffRoute` `+0x7674`) | **2,000ms (2초)** / **0m** | `0x0835deff` (`CMainFrm::onUserRgUpdate`)에서 `0x7674 > dwRemainDist`를 엄격 비교(`ja`)합니다. 기본값이 `0m`이면 항상 거짓(False)이 되어 **센터 우선 재탐색(`0x835e273`)을 건너뛰고 즉시(0초) 로컬 오프라인 재탐색(`0x81820a0(0,0)`)**으로 진입합니다. |
| **2. 숨겨진 순정 설정 파일** | `0x08156d60` (`CProfileDev::CheckCenterOffRouteTimerInfo`) + `0x0815cc59` (`/navi/DATA`) | 파일 미존재 시 기본값 사용 | 순정 `APPNAVI`가 부팅 시 **`/navi/DATA/OFFROUTE.txt`**(Windows SD: `E:\DATA\OFFROUTE.txt`)를 읽습니다. 형식은 `<초>/<km>` (`Time`: 1~29초 권장, `0x0811e7b2` 60초 예산 내 / `Dist`: 10~300km). |
| **3. 주기적 재탐색 & 음영 로컬 폴백** | `0x08115940` (`nTrafficReroute`, `0x493e0`=5분 블루링크 / `0x927c0`=10분 로컬) + `0x081262bb..0x081266ee` (`execTrafficReRoute`) | 3G 정상 시 블루링크 5분 재탐색, 3G 음영 시 로컬 폴백 | `nTrafficReroute`가 ON이면 5분마다 블루링크 센터 재탐색을 실행합니다. **3G 정상(`nShowPopupType==0`) 구간에서는 로컬 `option.kr.traffic`을 검사하지 않고 블루링크 재탐색을 수행**하지만, **3G 음영(`nShowPopupType!=0`)에서는 로컬 폴백 분기로 내려온 뒤 `0x08126397`에서 로컬 `option.kr.traffic`이 ON이면 로컬 오프라인 재탐색(`0x0812656c`)으로 기존 블루링크 경로를 덮어써 파괴**합니다. 반대로 로컬 `option.kr.traffic`이 OFF이면 `0x081263a5`(`Cancel execTrafficReRoute`)로 **로컬 폴백만 취소하고 기존 블루링크 경로(`route_type=6`)를 유지**한 채 5분 타이머를 다시 겁니다. |

### CarPlay / AA 동시 사용 시 순정 내비 CPU 보호 (`dh-ui.py` 독립 CAN `0x0115` 감시)
> **R1.4.18부터 기본 꺼짐**: AA·CarPlay 중에는 휴대폰 내비가 항상 우선이며, 순정 경로가 생겨도 HUD·계기판과 CPU 우선순위를 가져가지 않습니다. 아래 동작은 SD `AA_INSTALL`·`CP_INSTALL`·`WC_INSTALL` 중 한 곳에 빈 파일 `enable-stock-navi-hud`를 넣었을 때만 적용됩니다.

- 기존 `dh-ui.py`는 CarPlay/AA 화면이 떠 있을 때 배경의 `AppNavi`에 `nice +10` 및 CPU 0 고정을 적용했습니다.
- R1.4.1부터는 `dh-ui.py` 자체에 **읽기 전용 CAN `0x0115` 감시 스레드**(CAN 송신 0건, 커널 필터 `0x0115`, `/proc/uptime` 모노토닉 시계)를 내장했습니다:
  1. `disable-hud`가 켜져 있거나 CarPlay/AA 내비가 아직 시작되지 않은 상태에서도, 순정 내비의 경로 안내 또는 탐색(`b0=0x09`)을 직접 감지해 `AppNavi` 스로틀링과 디코더 CPU 0 고정을 즉시 해제합니다.
  2. 신호 대기·정체·장시간 센터 탐색 중에도 보호가 끊기지 않도록 `0x08` 유휴 3회 연속(최소 5초 경과) 또는 600초 상한 전까지 상태를 유지합니다(`aa-hud.py` 자체 송신 에코는 `/tmp/dh-hud-tx-0115`로 정확히 제외).
  3. **FPS 트레이드오프 안내**: 순정 내비 경로 안내가 활성인 동안 `AppNavi`가 정상 우선순위로 동작하므로 CarPlay/AA 화면 프레임률(FPS)이 다소 낮아질 수 있습니다. 최대 FPS를 우선하려면 SD 카드 `AA_INSTALL`/`CP_INSTALL`/`WC_INSTALL` 또는 `/rw_data/*`에 빈 파일 **`disable-oem-navi-priority`**를 생성해 이 보호 기능을 끌 수 있습니다.

---

## 2. 적용 방법 (3단계)

### 1단계: 순정 내비 메뉴 설정 (2가지 구분 적용 — 핵심)
블루링크 5분 실시간 자동 재탐색은 그대로 살리면서 3G 음영 구간의 로컬 덮어쓰기 폴백만 막으려면 아래 2가지를 구분해 설정하세요:
1. **주기적 자동 재탐색 (5분 블루링크 재탐색, `nTrafficReroute`) : ON 유지**
   - 5분(`300,000ms`)마다 블루링크 센터 실시간 교통 자동 재탐색이 계속 동작합니다.
2. **로컬 경로 탐색 옵션(추천경로 등)의 TPEG `교통정보 반영` (`option.kr.traffic`) : OFF**
   - **3G 정상 구간**: `execTrafficReRoute`가 이 항목을 보지 않고 블루링크 5분 자동 재탐색을 정상 실행합니다.
   - **3G 음영 구간**: 로컬(TPEG) 덮어쓰기 폴백만 취소(`Cancel execTrafficReRoute`)하고 기존 블루링크 경로(`route_type=6`)를 유지하며, 음영을 벗어나면 다음 5분 주기에 블루링크 재탐색이 자동 재개됩니다.
   - *(참고: 블루링크를 쓰지 않는 일반 오프라인 경로 탐색에서는 TPEG 교통정보가 반영되지 않습니다.)*

### 2단계: `DATA/OFFROUTE.txt` (`20/300`) 적용
- `sd_patch/bluelink_fix/Apply-Bluelink-Fix.cmd`를 실행하거나,
- `sd_patch/bluelink_fix/OFFROUTE.txt` 파일을 순정 SD 카드의 **`<SD>:\DATA\OFFROUTE.txt`** 경로에 복사합니다.
  - 파일 내용 (순수 ASCII LF): **`20/300`**
  - **동작 변화**: 기존 기본값(`0m` → 이탈 시 센터 생략 후 즉시 로컬 재탐색)에서, 남은 거리 **300km 미만** 구간 이탈 시 **최대 20초간 블루링크 센터 우선 재탐색**을 기다리도록 변경됩니다(남은 거리 300km 이상은 기존 순정 동작 유지, `0x0811e7b2` 60초 총 예산 내 40초 지연 응답 대기 포함).
  - **음영 구간 트레이드오프 (필독)**: 실제 3G 완전 단절 구역에서 경로를 이탈하면 로컬 재탐색으로 넘어가기 전까지 **최대 20초**(시속 100km/h 기준 약 550m 주행) 동안 안내 재계산이 지연될 수 있습니다. 실차 주행 후 필요에 따라 `10/300`(빠른 로컬 전환) ~ `29/300`(순정 허용 최대 대기) 범위로 직접 조정할 수 있습니다.

### 3단계 (선택): 3G 음영 구간 정밀 진단 로거 활성화
주행 중 음영 진입 시 원인이 **물리적 3G 단절(`ModemDataStatus=0`) / 안테나·TMU 문제 / 서버 응답 지연** 중 무엇인지 타임스탬프로 확인하려면 읽기 전용 진단 로거를 켤 수 있습니다.
- SD 카드 루트에 빈 파일 **`<SD>:\enable-bluelink-diag`** 생성 (또는 `Apply-Bluelink-Fix.cmd`에서 `[2]` 선택)
- **읽기 전용 `dbus-monitor`**: 차량 서비스(`MOSTManager`/`MicomManager`/SOS)에 대한 호출이나 MOST 쓰기 명령이 전혀 없습니다(세션 버스 데몬 연결을 위한 표준 `Hello`/`AddMatch` 관리 호출만 사용).
- 실행 중 `dh-arbiter.py`가 10초마다 플래그 존재 여부와 로거 생존 상태를 점검합니다(플래그 제거 시 즉시 중단, 비정상 종료 시 30초 쿨다운 후 자동 재시작).
- **로그 수집 방법**: 주행 로그는 헤드유닛 내부 **`/rw_data/tmu-diag.log`**에 기록됩니다(256KB 순환, `.old` 1개 유지). **PC에 SD 카드만 꽂아서는 복사되지 않으며**, 주행 후 **정차 상태에서 차량 `업데이트`(`AppUpgrade`)를 1회 실행**해야 로거 중지 후 **`<SD>:\DH_LOGS\tmu-diag.log`**로 안전하게 복사됩니다(부팅 시 `/navi`가 이미 RW 마운트된 예외 경우에만 자동 복사).

#### `tmu-diag.log` 상태 코드 (`BIN/APPNAVI` `0x08095980` 정적 분석)
- `ModemDataStatus = 1` : 3G 정상 연결 (`NETWORK_3G_CONNECTED`)
- `ModemDataStatus = 2` : 3G 데이터 송수신 중 (`TRANSFERRING_DATA_VIA_3GNETWORK`) — **정상**
- `ModemDataStatus = 0` : 네트워크 끊김 (`NO_NETWORK_CONNECTED`)
- `ModemDataStatus = 3/4` : GPRS, `5/6` : HSPA
- `ModemDataStatus = 238` : 서비스 미개통 (`SERVICE_NOT_ACTIVATED`)
- `ModemDataStatus = 255` : 모뎀 상태 비정상 (`INVALID_MODEM_STATUS`)
- *(참고: 상태 코드만으로는 안테나 불량·기지국 음영·서버 장애를 단일 원인으로 단정할 수 없으며, `ModemLevel` 추이 및 `GISDataAvailableError`와 함께 종합 판단해야 합니다.)*

---

## 3. 복원 (롤백) 범위 안내

- **`DATA\OFFROUTE.txt` 삭제** (또는 `Apply-Bluelink-Fix.cmd` `[3]`): `APPNAVI`의 이탈 타임아웃/거리 설정만 순정 기본값으로 복원됩니다(기존 백업 `.bak`이 있으면 원복).
- **로컬 경로 옵션의 `교통정보 반영`**: 차량 순정 내비 메뉴에서 직접 다시 ON으로 되돌려야 합니다.
- **`enable-bluelink-diag` 삭제**: `dh-arbiter.py`가 10초 내 로거를 중지합니다(다음 부팅에서도 실행되지 않음).
- **패치 코드 자체(`R1.4.1`) 복원**: [R1.4.0 릴리즈](https://github.com/PAPA-H/genesis-dh-carplay-androidauto/releases/tag/R1.4.0)의 파일 또는 `recover` 패키지로 업데이트하면 이전 버전/순정 상태로 완전히 되돌릴 수 있습니다.

---

## 4. 솔직한 한계 안내 (실차 검증 필요 사항)

- `OFFROUTE.txt` 파서(`/navi/DATA/OFFROUTE.txt`), 기본값(`2s / 0m`), `execTrafficReRoute` 분기는 `BIN/APPNAVI` 정적 역어셈블리 분석으로 확인했으나, **실차에서 `OFFROUTE.txt` 로딩 및 실제 센터 대기 시간·`0x0115` 프레임 간격은 주행 검증이 필요합니다.**
- 물리적인 KT 3G 기지국 음영/종료 구역, 샤크핀 안테나·동축케이블 열화, 또는 외부 TMU(IBOX) 모뎀 하드웨어 자체의 끊김은 소프트웨어 설정만으로 물리적 수신 감도를 복구할 수 없습니다.
