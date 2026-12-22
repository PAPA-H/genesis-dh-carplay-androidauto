# DH 순정 헤드유닛용 Android Auto 수신기 (2026-12-14 시작)

목표: 2015 제네시스 DH 9.2" 순정 MeeGo(i386, glibc 2.15, Qt 4.8, GStreamer 0.10)에서 도는 Android Auto 헤드유닛 쪽 프로그램. 아이폰은 AA→카플레이 변환 동글(AI 박스 계열)로 붙인다.

## 구조

- 언어: C 하나의 실행 파일(`aahu`). Qt5·Boost가 필요한 openauto/aasdk 대신 가볍게 만든다.
- USB: 게스트 `libusb-1.0.so.0`(동적). 폰(또는 동글)을 AOA(Android Open Accessory) 모드로 바꾸고 bulk 엔드포인트로 AA 프레임을 주고받는다.
- 암호화: mbedTLS 2.28 정적 링크(TLS 1.2). 게스트 OpenSSL 1.0.0c는 TLS 1.2가 없어 쓰지 않는다. 헤드유닛 인증서는 aasdk 공개 소스의 값을 쓴다.
- 메시지: nanopb(aasdk `aasdk_proto` 97개를 C로 변환, FT_POINTER + PB_ENABLE_MALLOC).
- 영상: H.264 → GStreamer 0.10 `appsrc ! h264parse ! vaapidecode`(실차 EMGD 하드웨어), VM에서는 `ffdec_h264`.
- 소리: PCM → GStreamer `alsasink`/pulse. 터치: X 포인터 → AA 터치 이벤트.
- 순정 연결: 순정 앱은 그대로 두고, 미디어 앱이 앞에 있을 때 그 위에 AA 화면을 덮는다(아래 5번).

## 빌드

WSL `~/.cache/dh-lab/aa` (third_party: aasdk 참고용, mbedtls v2.28.8, nanopb 0.4.9; venv: protobuf 도구; gen: nanopb 생성 코드). `build_deps.sh`가 zig 0.13으로 `x86-linux-gnu.2.15` 정적 라이브러리를 만든다.

## 진행

1. [완료] 의존성: mbedTLS 정적 라이브러리, AA 메시지 C 코드 생성 (nanopb 생성물은 결국 안 쓰고 `src/aahu.c` 안의 작은 protobuf 쓰기/읽기로 대신함)
2. [완료 2026-12-14] `src/aahu.c`: 프레이밍(분할·재조립), 버전 1.1, TLS 1.2(ECDHE-RSA-AES256-GCM), 인증 완료, 서비스 탐색 응답(입력·센서·영상 720p30·오디오 3·마이크), 채널 열기, 센서(주행 상태·주야), 영상·오디오 설정/시작/미디어 ack, 오디오·내비 포커스, ping, 종료. USB AOA 전송(libusb-1.0 dlopen)은 들어 있으나 폰이 없어 미확인.
   - 시험: `test/run_loopback.sh` — `test/fakephone.py`가 폰 쪽을 흉내 내고(파이썬 ssl 서버) H.264가 받는 쪽에서 바이트 그대로 나오는지, 61프레임 디코드되는지 확인. 호스트 빌드와 i386 빌드(게스트 glibc 2.15 라이브러리로 실행, `AAHU_GUEST=1`) 둘 다 통과.
   - 알게 된 것: aasdk 헤드유닛 인증서의 날짜가 `-0700` 오프셋 UTCTime이라 mbedTLS가 거부 → `build.sh`가 x509.c에 작은 패치. zig의 i386 시작 파일(glibc 2.33 Scrt1)은 게스트 glibc 2.15에서 `__environ`이 깨짐(getenv에서 죽음) → zig로 컴파일만 하고 게스트 rootfs의 crt1/crti/crtbegin/libgcc로 lld 링크.
3. [완료 2026-12-14] VM 안에서 영상·터치 확인. `lab/aa-lab.sh`가 VM을 다시 켜고(빌드 → mkfake → 시작) 가짜 폰을 QEMU 시리얼(`aa.sock` ↔ 게스트 `/dev/ttyS0`)에 붙임. 게스트에서는 fakemicom DIAG가 150초에 `lab/run-aahu.sh` 실행.
   - 영상: 순정 GStreamer 0.10 `fdsrc ! h264parse ! ffdec_h264 ! ffmpegcolorspace ! ximagesink` → 순정 화면 위에 1280×720 전체 표시(`meego/fakemicom/aa-vm.png`). X 접속에는 AppHomeMenu 환경의 `XAUTHORITY=/home/meego/.Xauthority`가 필요.
   - 터치: `aahu -i /dev/input/eventN -g -T 1280x768` (evdev 직접 읽기, 독점) → QMP 절대 좌표 탭 (640,360)·(200,600)이 폰 쪽에 같은 좌표의 press/release로 도착.
   - 게스트 준비: 8250 모듈 로드(시리얼), atkbd 제외 시도(udev가 다시 올림 — 남음).
   - 게스트 명령 채널(`/dev/ttyS1` + `meego/fakemicom/gsh.sh`): 해결. IRQ3가 안 들어와서 UART를 폴링(irq 0)으로 바꾸고, udev가 45초쯤 포트를 다시 등록하므로 부팅 80초 뒤에 연다.
   - 세션 유지: `aahu`가 폰이 끊기거나 종료해도 다시 기다림(재연결 루프), 5초 ping, 20초 무응답이면 끊김 처리. `-1`은 한 세션 뒤 종료(시험용). `test/run_reconnect.sh` 통과(정상 종료 → 갑작스런 끊김 → 재연결).
4. [결정 2026-12-14] 오디오는 차의 블루투스로 간다. 기본은 AA 오디오·마이크 채널을 알리지 않음(`-a`일 때만 알림). 폰 소리는 BT A2DP로 순정 미디어 앱이 재생.
5. [VM 확인 2026-12-14] 순정 화면 연결: 미디어 자리. `aahu -D AppMediaPlayer`가 X 창을 0.3초마다 보고, 순정 미디어 앱이 앞에 있고 폰이 연결돼 있을 때만 AA 화면을 맨 위로 올리고 터치를 독점한다. 다른 앱이 앞에 오면 숨기고 터치를 돌려준다.
   - 흐름: HOME → 미디어(하위 메뉴, AppHomeMenu 안) → 미디어 앱이 여는 항목 → AA. VM에서는 폰·USB가 없어 「자연의 소리」로 확인(`meego/fakemicom/media-6.png`). 실차에서는 폰이 BT로 붙어 있으면 「블루투스 오디오」 항목이 생기고, 그게 미디어 앱을 연다.
   - DMB(AppMobileTv) 자리를 먼저 시도했으나 VM에서 앱이 죽어(signal 11) 앞으로 오지 않음. 오너가 미디어 자리로 정함.
   - 화면 초점 알림(VideoFocusIndication): AA를 보이면 FOCUSED, 숨기면 UNFOCUSED를 폰에 보낸다(숨긴 동안 폰은 영상을 멈춤). 폰이 UNFOCUSED를 요청하면(AA 런처의 「나가기 · 차 화면으로」) AA를 숨기고, 미디어 앱이 한 번 뒤로 갔다가 다시 열리면 AA가 다시 뜬다. VM 확인 2026-12-14: 나가기 → 순정 「자연의 소리」 화면(`meego/fakemicom/exit-3-final.png`), HOME → 미디어 → 다시 AA → 다시 나가기까지 통과. 가짜 폰은 왼쪽 위 100×100 탭을 나가기 버튼으로 흉내 낸다.
   - 그래서 폰이 연결된 동안 USB 음악·영상을 보려면 AA의 나가기를 한 번 누르면 된다. BT 오디오 화면일 때만 덮는 방식은 미디어 앱 밖에서 소스 모드를 알 길이 없어(창 이름·QML 모두 같음) 보류. 하위 메뉴 한 번을 줄이려면 HOME 바이너리 수정이 필요해서 보류.
6. [준비 완료 2026-12-14] 실제 안드로이드 폰 PC 시험: 폰 → Windows USB → usbipd → WSL → `aahu -u`(AOA 전환 후 18D1:2D00/2D01 연결). 화면은 `test/viewer.py`(WSLg 창, PyAV 디코드), 마우스 클릭은 FIFO(`-P`)로 터치 전달. 실행: `wsl -u root -e bash androidauto/lab/pc-phone.sh` (가짜 폰 확인: `... pc-phone.sh -t HOST:PORT`, 통과).
   - USB 읽기는 64 KB 버퍼로 받아 나눠 줌(작은 bulk 읽기는 OVERFLOW). AOA 전환 뒤 2초 기다렸다 다시 찾음.
   - 오너 준비: usbipd-win 설치, 폰 bind/attach(`--auto-attach`: AOA 전환으로 다시 붙을 때 자동 재연결), 폰의 Android Auto 개발자 설정 「알 수 없는 출처」 켜기, AOA 모드 폰 자동 공유(`usbipd policy add --effect Allow --operation AutoBind --hardware-id 18d1:2d00` · `2d01`).
   - [성공 2026-12-15] Galaxy Z Flip3(SM-F711N, AA 프로토콜 1.7): AOA 전환 → TLS → 서비스 탐색 → 채널 열기 → 720p 영상 → 실제 AA 대시보드(TMAP·벅스·전화) 표시(`test/phone-now.png`).
   - 알게 된 것: 오디오 채널이 없으면 폰이 서비스 탐색 응답 직후 끊는다. 마스크 시험(1 미디어 · 2 안내 · 4 시스템 · 8 마이크): 0 · 1 · 6 · 7 · 8 거부, 14 · 15 수락. 기본값을 14(미디어만 빼기)로 바꿔 음악은 블루투스(A2DP)에 남긴다. 안내 음성·시스템음은 AA로 오므로 차에서 재생 경로가 필요(할 일).
   - 세션이 끝나면 폰의 AA가 닫혀 같은 액세서리로는 응답이 없다 → USB 세션 끝마다 `libusb_reset_device`로 폰을 원래 모드로 돌리고 다시 전환.
7. [구현 2026-12-15] 안내 음성·시스템음 재생 (차에서는 미확인):
   - 순정 방식 조사: 내비 안내는 `UIStateManagerDaemon` OpenNaviVoice → `librpmclient` `RPMClientMix(0x70, on)` → 세션 버스 `com.lge.car.micom` `/` `com.lge.car.micom.audioif.ProcessAudioControlMessage(int 0x112, int 채널, int 켬)` → Micom 명령 0x0112(응답 신호 `LgeDBus_AudioMixCHCtrl` 0x8112). 채널 0x70 = 내비, 0x2a = BT 믹스. ALSA 기본은 hw:0,1, 순정 음성(AppVR TTS)은 plughw:0,0.
   - `aahu -M 명령`: 도우미를 한 번 띄우고 안내(ch5)·시스템음(ch6) 시작/정지 때 `on <ch>` / `off <ch>` 를 보냄. 정지 때 플레이어(`-S`/`-Y`)를 닫아 소리 장치를 놓고 나서 믹스를 닫음. 세션 끝에도 닫음.
   - `lab/aa-mix.py`(게스트 python 2): UISM 의 세션 버스 주소와 사용자(uid 500)로 바꿔 붙음(root 로는 버스가 응답 안 함). 응답 없는 호출(introspect 안 함). 게스트 python 시작이 VM 에서 ~8초라 도우미는 계속 떠 있게 함.
   - `run-aahu.sh`: `-S`/`-Y` = `aplay -D ${AAHU_VOICE_DEV:-plughw:0,0}` 16 kHz 모노, `-M aa-mix.py`.
   - 확인: 가짜 폰 시험에 안내 2회(시작→PCM→정지) 추가, 4조합·재연결 통과. VM 에서 aa-mix.py → micommanager → Micom 명령 0x0112 3회(켬·끔·마무리) 확인(rules.py DIAG 250초).
   - 차에서 볼 것: 실제 안내 소리가 나오는지, 장치가 plughw:0,0 이 맞는지, 음악(BT)이 안내 동안 줄어드는지.
8. [경로 확정 2026-12-15] 실차 설치 — 순정 서명 우회 없이, 쓰기 가능한 부팅 훅 사용:
   - 순정 업데이트 매체(작업 폴더 루트: `.lge.upgrade.xml`·`AppUpgrade`·`HU/`)는 코드 서명(RSA/ECDSA, `genesis.keystore`, `.sign`)으로 보호됨 → 펌웨어 교체·서명 우회는 범위 밖, 안 함.
   - 대신 순정이 이미 쓰는 길: `/` 와 `/boot` 는 읽기 전용(sda2)이지만 `/rw_data`(sda7)·`/usr_data`·`/common_data` 는 쓰기 가능한 ext4. `/home` → `/rw_data/home`. 순정 `rc.local` 이 매 부팅마다 `/home/meego/myip.sh` 를 실행함(쓰기 가능 위치).
   - 순정 엔지니어링 모드(`AppEngineering`)가 바로 이 파일을 만들고 `chmod 755` 함. 같은 모드에 콘솔/SSH 토글(`/app/data/AppEngineeringMode/console_on_`, `/etc/lgeconfig/usb_eth_debug`, `/home/meego/.ssh/authorized_keys`, usb0 네트워크)도 있음.
   - 설치안: ① 엔지니어링 모드로 usb0 네트워크+SSH 켜서 PC에서 접속 ② AA 파일(`aahu`·`aa-mix.py`·`run-aahu.sh`·mbedTLS 등)을 `/rw_data/` 아래 폴더에 복사 ③ `/home/meego/myip.sh` 끝에 런처 한 줄 추가(기존 내용 보존). 폰 꽂힘 감지→미디어 자리 AA는 기존 설계대로.
   - 확인할 것(차): 엔지니어링 모드 진입 방법, myip.sh 기존 내용, usb0/SSH 접속, `/rw_data` 쓰기, 부팅 후 자동 실행. **차에 쓰는 단계는 오너 확인 뒤 진행.**
   - [묶음 완성 2026-12-15] `car/` : `install.sh`(파일 검사·공간 확인·/rw_data/aahu 복사·myip.sh 에 시작 블록 추가, 백업, 두 번 실행해도 한 번만), `uninstall.sh`(블록 제거·원상 복구), `start-aa.sh`(순정 UI 대기 후 aahu 유지, 10회 연속 실패 시 멈춤, 끄기 파일 /rw_data/aahu/disable 또는 SD카드 AA_INSTALL/disable), `README-설치.txt`, `aahu.conf.example`. `make-bundle.sh` → `stage-dist.sh` 로 `car/dist/AA_INSTALL` 생성(aahu strip 800 KB, MD5SUMS). `test_install.sh` 가짜 루트 14건 통과(sh·bash).
   - aahu USB: 안드로이드 제조사 장치에만, 꽂힐 때 한 번만 AOA 요청, 애플 제외(`-U` 는 PC 실험용 전체). 실제 폰(SM-F711N)으로 전환·TLS·서비스 탐색 재확인.
   - VM 끝까지 시험은 VM 자체 멈춤(게스트 250초 뒤 새 프로세스 정지) 때문에 미완.
9. SD카드: 지금 꽂힌 건 1.9GB 「CARD」(2012년 `uupd.bin` 있음, 16GB 아님). 설치는 카드 굽기가 아니라 위 USB-네트워크 복사 방식이 더 안전. 카드로 가려면 차의 읽기 형식 확인 필요.

## 라이선스 메모

헤드유닛 인증서·키와 프로토콜 상수는 aasdk(GPLv3) 공개 소스에서 가져온다. 개인 차량용으로만 쓰고 배포하지 않는다.

## 한계

VM에는 AA를 보내는 폰 쪽이 없다. 프로토콜 동작은 실차(동글+아이폰)에서만 끝까지 확인된다. 메시지 정의는 aasdk의 proto3 판이라 0 값 필드가 빠진다. 필요하면 proto2로 바꾼다.
