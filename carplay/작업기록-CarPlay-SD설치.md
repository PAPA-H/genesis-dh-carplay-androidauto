# DH 헤드유닛 Apple CarPlay — 작업 기록 (SD카드 설치까지)

> 2015 제네시스 DH 9.2" 순정 헤드유닛(Intel Atom x86, MeeGo Linux, 펌웨어 DH.KOR.SOP.00.065)에
> 무선 Apple CarPlay를 올리는 작업의 전체 과정 기록. 오너의 아이폰 + CarLinkit 동글 방식(최종 방향).
> 작성 2026-12-15.

---

## 0. 최종 방향

- **CarPlay (동글 방식, addy99o식)** — 오너 확정: "2번방식으로 가야해. 여기가 최종이야."
- 아이폰은 유선 CarPlay가 **물리적으로 불가**(이 차의 콘솔 USB는 host-only, USB role-switch 없음).
  → **CarLinkit CPC200-CCPA 동글**이 Apple MFi 인증 + 무선 링크를 맡고, 우리 앱(dhcp)이
  영상·소리·터치·버튼·마이크를 순정으로 처리.
- 이전 Android Auto 수신기(aahu)는 최종 목표 아님. 공유 부분(AV 통합, 설치 경로, myip.sh 훅,
  USB 안전 스캔)은 재사용.

---

## 1. CarPlay 클라이언트 `dhcp` 구현

- 새 단독 바이너리 `DH_CarPlay/carplay/src/dhcp.c` (~700줄). aahu의 libusb-dlopen USB 계층 재사용,
  AOA·TLS·protobuf 제거(동글 링크는 평문 bulk).
- CarLinkit USB 프로토콜 구현 (node-CarPlay rhysmorgan134 + carlinkit-cluster-video coalsi 참조):
  - 16바이트 프레임 헤더(magic 0x55AA55AA, length, type, ~type)
  - 메시지: Open·Plugged·Phase·VideoData(0x06)·AudioData(0x07)·Touch(0x05)·Command(0x08)·
    SendFile(0x99)·HeartBeat(0xAA, 2초)·BoxSettings(0x19)·SoftwareVersion(0xCC) 등
  - 시작 시퀀스: SendFile(dpi/night/hand/charge) → Open(1280×720/fps20/format5) → box_name →
    BoxSettings → wifiEnable/wifi5g/mic/audioTransferOff → +1초 wifiConnect → 2초 하트비트
  - 영상: 20바이트 서브헤더 제거 → H.264 Annex-B를 `-V` 싱크(gstreamer)로
  - 소리: decodeType별 레이트 인식(미디어 48k/스테레오 ↔ Siri/통화 16k/모노), 싱크 자동 재생성
  - 터치: evdev 정규화(0..1 → 0..10000), 핸들 버튼 command, Siri/통화 때만 마이크 게이팅
  - X11 창 관리: 순정 앱(기본 AppMediaPlayer)이 전경일 때만 영상 창 올림 + video focus
- 빌드: zig cc → i386(x86-linux-gnu.2.15, -march=atom), lld로 게스트 rootfs crt/libc 링크.
  libusb·libX11은 런타임 dlopen. 산출물 `dhcp-i386`(car), `dhcp-host`(WSL test).

## 2. 로컬 검증 (하드웨어 없이 가능한 전부)

- **프로토콜**: `carplay/test/fakedongle.py` — 가짜 CarLinkit 동글. 전체 시작 시퀀스 + 영상/소리/
  터치/버튼/Siri 마이크 게이팅 전부 검증. PASS.
- **레이트 오디오**: `carplay/test/rate_audio_test.py` — 48000/2 → 16000/1 → 48000/2 싱크 재생성. PASS.
- **게스트 libc 로드**: dhcp-i386-guesttest가 순정 glibc 2.15(ld-linux.so.2)로 완전히 해석되고
  usage 출력, 죽은 transport에서 크래시 없이 종료. PASS.
- 빌드 경고 0.

## 3. VM(QEMU) 환경 — 검은 화면 미스터리와 해결

- 랩 환경: WSL Ubuntu `~/.cache/dh-lab`에 zig·게스트 rootfs·QEMU. 가짜 Micom(`meego/fakemicom`)으로
  순정 UI를 부팅. `wsl -e bash`로 접근.
- **중간 오판(정정함)**: 한때 "QEMU에 XVideo/GPU 오버레이가 없어 영구 검은 화면"이라 결론 → **틀림**.
  그 검은 화면은 **이전 세션에서 멈춰 있던 VM**을 캡처한 것이었음.
- **진상**: 새로 부팅하면 순정 UI가 완벽히 렌더링됨. 동의함 화면·홈 화면 정상 표시(오너도 확인).
  - 교훈: screendump 신뢰 전에 VM이 방금 부팅됐고 uptime이 응답하는지 확인, 옛 qemu는 먼저 kill.

## 4. VM에서 CarPlay 영상 실제 렌더링 — 통과

- 가짜 동글 피더 `carplay/lab/cp-vmfeed.py`: dhcp를 파이프(-t)로 띄우고 컬러바 H.264를 CarPlay
  프로토콜로 흘려보냄. (핵심 버그 수정: 파이프 fd 2개를 자식에게 넘겨야 함 — py3 `pass_fds`,
  py2.6 `close_fds=False`. 안 넘기면 dhcp의 쓰기가 실패하고 세션 종료.)
- 컬러바 H.264: host ffmpeg로 생성(`smptebars 1280×720 → libx264 baseline → Annex-B`).
  게스트 gstreamer-0.10은 vaapi디코드는 있으나 H.264 **인코더가 없어** host에서 미리 인코딩.
- 런처 `carplay/lab/cp-vmtest.sh`: 순정 X 쿠키 빌려와 `fdsrc ! h264parse ! {vaapidecode|ffdec_h264}
  ! ximagesink`로 전체화면. mkfake CP_ON=1이 번들 심고, rules.py가 부팅 150초에 실행.
- **결과**: 새로 부팅한 순정 VM 화면에 **SMPTE 컬러바가 전체화면으로 렌더링**됨(screendump 확인).
  dhcp 로그: session running / firmware 1.0.0 / phone plugged type 3 / phase 8 streaming.
  스크린샷: `carplay/lab/cp-vm-success.png`.
- **남은 한계**: VM은 소프트웨어 디코드(ffdec_h264)로 떴음. 실차 720p는 vaapi/emgd 하드웨어 디코드가
  필요하고, 그건 QEMU의 가짜 GPU로는 확인 불가 → 실차 전용 확인 항목.

## 5. 메모리카드 설치 번들

- `carplay/car/` 번들: install.sh(/rw_data/dhcp 복사 + myip.sh 훅, 서명 영역 안 건드림, MD5 검증,
  공간 체크, 멱등, 끄기 스위치), uninstall.sh, start-cp.sh(부팅 루프), run-dhcp.sh(실차 런처),
  dhcp.conf.example, make-bundle.sh, stage-dist.sh, test_install.sh(14 케이스), README-설치.txt.
- **설치 테스트 14/14 PASS** (sh·bash 양쪽).
- 배포본: `carplay/car/dist/` → `CP_INSTALL/` + `AppUpgrade`.

## 6. meego 암호 블로커 — 해결 (크랙·서명우회 없음)

이번 작업의 가장 큰 진전. 오너 선택: **"화이트리스트 (검증됨, 안전)"**.

### 문제
- 셸 설치(엔지니어링 모드 Console On → ttyPCH2 셸 또는 SSH)는 **meego 로그인 암호**가 필요.
  /etc/shadow에 root·meego 모두 실제 $6$ 해시 → **크랙하지 않음(인증 우회, 범위 밖)**.

### 발견한 순정 메커니즘 (rootfs 정적 분석)
- 순정 `UIStateManagerDaemon`이 **`/navi/AppUpgrade`(SD 루트)를 `/tmp/AppUpgrade`로 복사해
  `sudo /tmp/AppUpgrade -USB`로 root 실행**. (바이너리 문자열: `/navi/AppUpgrade`, `/usr/bin/sudo`,
  `/tmp/AppUpgrade`, `-USB`, "sudo process started successfully", PrepareUpdateEnv→StartUpdateApp)
- 순정 `/etc/sudoers`가 그 실행을 **meego에게 암호 없이** 허용:
  ```
  Cmnd_Alias EUPGRADE = /tmp/AppUpgrade
  Cmnd_Alias COPY     = /bin/cp
  Cmnd_Alias MYPROGS  = EUPGRADE,COPY,HUPGRADE
  meego  ALL=(root)NOPASSWD:SETENV:MYPROGS
  meego  ALL=(root)NOPASSWD:/bin/mount
  ```
- 이것은 서명된 `/navi/.lge.upgrade.xml`(RSA/암호화 순정 업데이트)과 **별개의, 서명 없는 실행 슬롯**.
  순정이 설계상 열어 둔 길이라 **서명 검증 우회가 아님**.

### 라이브 실증 (VM)
```
su -s /bin/sh meego -c "sudo -n /tmp/AppUpgrade -USB"
→ CARPLAY_SUDO_OK uid=0
```
`sudo -n`(암호 필요 시 실패)이 성공했고 **uid=0(root)** 획득. 암호 없이 root 확정.

### 커뮤니티 교차검증
- genesisowners 스레드 16531(emulamer, US 2015 Ultimate): System Info→Update가 USB 루트 AppUpgrade를
  `/tmp/AppUpgrade`로 복사해 root `-USB` 실행. root SSH 암호 `meego`, USB-이더넷(mcs7830) +
  `/tmp/force_eth_debug`(DHAVN_UcsDaemon이 봄)로 eth0 100.1.1.100 root SSH도 가능.

### 구현
- `carplay/car/AppUpgrade` 부트스트랩: SD 루트에 놓임. root로 실행되면 CP_INSTALL/install.sh를 돌림.
  안전장치: 우리 번들(CP_INSTALL/install.sh + MD5SUMS)이 옆에 있을 때만 동작, MD5 검증 실패 시 거부.
  로그는 SD 루트 + /rw_data에. 구문 체크·체인 드라이런 통과.
- make-bundle.sh/stage-dist.sh가 AppUpgrade를 SD 루트에(CP_INSTALL 옆) 배치.

## 7. SD카드(E:) 기록

- E: = 내비게이션 업데이트 SD카드(LG 내비 업데이터 생성: HU/LIB/BIN/DATA/IBOX.tar/.lge.upgrade.xml/
  GENESIS_DH_2014_DIS_Bluelink.ver, 이전 AA_INSTALL 포함).
- **추가**: `E:\AppUpgrade` + `E:\CP_INSTALL\` (총 ~40KB, 카드 여유 433MB).
- **순정 파일 안 건드림** — AA_INSTALL 옆에 추가만.
- **MD5 무결성 전부 일치**(카드에서 직접 확인), 쓰기 버퍼 flush 완료.

---

## 실차 설치 순서 (오너, 암호·셸 불필요)

1. 이 SD카드를 **차 내비 슬롯**에 꽂기 (차에서는 `/navi`).
2. 홈 > 설정 > 시스템 정보 > **업데이트** 누르기 (또는 SD 삽입 팝업).
   → 순정이 `/navi/AppUpgrade`를 root로 실행 → install.sh가 `/rw_data/dhcp`에 설치 + myip.sh 훅.
3. 재시동.
4. CarLinkit 동글을 콘솔 USB에 꽂고 아이폰 페어링 → 홈의 「미디어」 → CarPlay.

**설치 확인**: SD 루트의 `cp-appupgrade.log`에 "install.sh OK" / 차 안 `/rw_data/cp-appupgrade.log`.

---

## 남은 실차 전용 확인 항목 (소프트웨어는 완성)

1. **버전 게이트**: Korean DH 펌웨어가 AppUpgrade 실행 전 업데이트 파일 버전 검사를 더 할 수 있음
   (문자열 "Old version of upgrade file is found"/"latest version"). US 유닛은 안 했음.
   만약 Update가 우리 AppUpgrade를 안 돌리면 → 대체 경로: 엔지니어링 콘솔에서
   `sh /navi/CP_INSTALL/install.sh` 1회(이쪽은 meego 암호 필요).
2. **하드웨어 디코드**: 실차 720p는 vaapi/emgd 실GPU 디코드 필요(VM은 SW로만 확인).
3. **실동글 테스트**: 실제 CarLinkit 동글 + 아이폰 무선 연결.
4. (선택) 마이크 에코(addy99o 미해결 이슈), 앨범아트/미디어 UI.

---

## 핵심 파일 경로

- 클라이언트 소스: `carplay/src/dhcp.c`
- 빌드: `carplay/build.sh` → `~/.cache/dh-lab/cp/build/dhcp-i386`
- 테스트: `carplay/test/fakedongle.py`, `carplay/test/rate_audio_test.py`
- VM 영상 테스트: `carplay/lab/cp-vmfeed.py`, `carplay/lab/cp-vmtest.sh`, `carplay/lab/cp-vm-success.png`
- 설치 번들: `carplay/car/` (AppUpgrade, install.sh, make-bundle.sh, stage-dist.sh, README-설치.txt …)
- 배포본: `carplay/car/dist/{AppUpgrade, CP_INSTALL/}`
- SD카드: `E:\AppUpgrade`, `E:\CP_INSTALL\`

## 보안·범위 원칙 (지킨 것)

- 서명된 순정 펌웨어 교체·서명 검증 우회 **안 함** (tslany식 SSD 이미지 교체 거부).
- root/meego 암호 해시 **크랙 안 함**.
- 설치는 순정이 제공하는 실행 슬롯(sudo /tmp/AppUpgrade) + 쓰기 가능 영역(/rw_data) + 순정 부팅 훅
  (myip.sh)만 사용.
- 오너의 개인정보는 외부 요청에 포함하지 않음.
- 실차 조작·기기 권한 변경은 오너가 수행.


---

## 8. 2026-12-20 업데이트 — 실차 1차 검증 · 듀얼(CarPlay+AA) 통합 · Carbon/Hydrogen 감사 · 향후 자동화

### 실차 확인 결과 (`E:\cp-appupgrade.log`, `E:\dh-hwinfo.log`)
- **순정 `AppUpgrade` 루트 실행 실차 통과**: 한국형 `DH.KOR.SOP.10.065`에서 버전 게이트 차단 없이 `/navi/AppUpgrade`가 `uid=0 (root)`, `arg=-SD`로 실행, `/rw_data` 1.13GB 여유 공간에 `CP_INSTALL`·`AA_INSTALL` 모두 정상 설치됨.
- **내비 미실행 원인 해결 (`Offset=0` Superfloppy)**: 16GB SD카드가 MBR 파티션 테이블 없는 `Superfloppy (Offset=0KB, MbrType=4 FAT16, 8KB)` 상태여서 차량 마운트가 거부됨 → 정상 32GB 카드(`MBR, Offset=4096KB, MbrType=12 FAT32 XINT13, 16KB`)와 동일하게 재파티셔닝 및 `BIN`/`LIB` 7개 대소문자 정규화(`APPNAVI`→`AppNavi`, `LIBIENGINE1.so`→`libiEngine1.so` 등) 후 내비게이션·`AppUpgrade`·안드로이드 AOA 연결 모두 즉시 정상 동작.
- **실차 하드웨어 확정**:
  - 커널 `Linux 2.6.37.6.10.8.DHAVN.7.66-1.1 i686`, Python 2.6, `libgstvaapi.so`/`libgstvaplugin.so`/`libgstmixvideoplugin.so`/`libgstxvimagesink.so`/`libgstximagesink.so` 모두 존재.
  - 터치스크린 `event0 ("LGE IVI MICOM Touchscreen")`은 **`B: ABS=2608000 0` — 순수 멀티터치 Protocol B 전용 (`ABS_X`/`ABS_Y` 없음)**. 물리 하드 키는 `event1`, 다이얼은 `event2`.

### 듀얼 통합 및 Carbon + Hydrogen 심층 감사 반영 사항
- **전용 플로팅 전환 버튼 + `VideoFocus` 데드락 해제 + 멀티터치 브리지 (`dh-ui.py`)**:
  - 상단 상태바 빈 공간(`x=160, y=22, 132x48`, 홈 버튼 옆)에 플로팅 `[ Android Auto ]` / `[ CarPlay ]` 버튼 표시(순정 `[↩ 뒤로]`와 비충돌, 16/24비트 색깊이 대응).
  - `1x1` `override_redirect` 프록시(`AppMediaPlayer`) + `1x1` 트리거(`gst-launch-init`)로 실폰 `VideoFocus` 닭-달걀 데드락 해제 + 3.5초 무응답 시 `VideoFocus` 펄스로 새 IDR 키프레임 요청.
  - `event0` 멀티터치 Protocol B를 디코딩해 `aahu`/`dhcp`의 `-P` FIFO로 전달(표시 중에만 `EVIOCGRAB`, 손가락 접촉 중 grab 방지, `SYN_DROPPED` 재동기화).
  - Python 2.6 / `ctypes` 안전화(`c_void_p` + `ctypes.string_at` + 원시 `XFree`, 불변 24바이트 `b'\x00'*24` `ioctl`).
  - **후방카메라(`AppCamera`) 최우선 자동 양보** + `1x1 marker_win`으로 `dhavn_wm` 상태바 아래 순정 앱 전환 감지 + `dhcp -U -d` 로그 감시로 CarPlay 내 순정 "차량(나가기)" 아이콘(`dongle command 3`) 및 `DHCP_BT_AUDIO=1`(`c 22`) 연동.
- **프로세스·FD·오디오·설치 안정화**:
  - 모든 자식 래퍼(`cp-video.sh`, `cp-audio.sh`, `cp-mic.sh`, `aa-video.sh`, `aa-voice.sh`, `aa-mix.py`, `dh-ui.py`) FD `>= 3` 닫기 + `/proc` 기반 `kill_tree` 전체 트리 종료.
  - USB 상호 배제(CarLinkit `1314` = CarPlay 전용, 탈착 12초 후 `aahu` 자동 복귀, 4.5초 USB 디바운스), `aa-voice.sh` 원자적 락, `cp-audio.sh` 150ms 안정화, `AppUpgrade` `diag-logs.txt` 누적 덤프 및 `install.sh` 포함 `MD5SUMS` 필수 검증.

### 향후 내비게이션 업데이트용 자동화 키트 (`DH_CarPlay/sd_patch/`)
- `Patch-SD.cmd` / `patch-sd.ps1`: 내비 SD카드 자동 감지, MBR/`Offset=0`/`MbrType` 자동 검사, 순정 ELF `AppUpgrade.stock.bak` 자동 백업, 듀얼 패치 적용·MD5 검증·순정 복원.
- `Compare-Fix-SD.cmd` / `compare-fix-sd.ps1`: 정상 SD카드 비교 진단, `Offset=0` Superfloppy/GPT 시 정식 MBR(`4MB` 오프셋) + FAT32(`16KB`) 재구성 + 내비 복사 + 대소문자 통일 + 패치 일괄 처리.
- `sd_patch/payload/`, `sd_patch/README.txt`, `sd_patch/작업기록-최종요약.md`: PC 어디로 옮겨도 단독 실행 가능한 포터블 구성 (`Downloads\NaU\` 바깥에 별도 보관 권장).
