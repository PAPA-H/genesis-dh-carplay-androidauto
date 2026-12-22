DH 순정 헤드유닛 Android Auto (aahu) 설치 묶음
================================================

무엇을 바꾸나
- 순정 펌웨어·서명된 파일은 건드리지 않아요.
- /rw_data/aahu 폴더(쓰기 가능한 영역)에 파일을 복사하고,
  /home/meego/myip.sh 끝에 시작 줄 3줄을 추가해요.
  (순정 /etc/rc.d/rc.local 이 부팅마다 myip.sh 를 실행해요.)
- 이 SD카드의 순정 파일(HU, DATA, .lge.upgrade.xml 등)은 그대로예요.
  AA_INSTALL 폴더만 추가했어요.

설치 순서 (서명된 순정 펌웨어는 건드리지 않아요)
  1) 엔지니어링(딜러) 모드 진입 — 순정 펌웨어에서 찾은 방법:
     - 순정 화면에서 설정(Settings) → 일반(General) 으로 들어가요.
     - 일반 화면 오른쪽의 스크롤 화살표 큐(위/아래 화살표 그림)를 길게 눌러요
       (약 1초 누름, onPressAndHold). 그러면 엔지니어링/딜러 모드가 떠요.
       (펌웨어 주석: 2021.03.05 "dealer mode entering System→General", 국가 구분 없이 동작)
     - ※ 이 조작은 실차에서 한 번 확인해 주세요. 큐의 정확한 위치·누름 시간은
       화면에서 봐야 확실해요. 안 되면 설정의 다른 하위 화면(시스템 등)도 길게 눌러 보세요.
  2) 셸 열기 — 엔지니어링 모드에서 「Console On」
     - Console On 을 누르면 /etc/inittab_console_ctl on 이 실행되고,
       직렬 콘솔 ttyPCH2 (115200bps) 에 로그인 셸이 떠요.
     - 접속: 헤드유닛 뒤 직렬 포트에 USB-직렬 어댑터를 연결하거나,
       엔지니어링 모드에서 usb0 네트워크 + SSH 를 켜고 meego 계정으로 접속
       (sshd: AllowUsers meego@172.16.0.101 · PermitRootLogin no · 비밀번호 허용).
  3) 설치 스크립트 1회 실행
       sh /navi/AA_INSTALL/install.sh
     - 내비 SD카드는 차에서 /navi 로 연결돼요.
     - install.sh 가 /rw_data/aahu 에 복사하고 /home/meego/myip.sh 에 시작 줄을 넣어요.
       myip.sh 는 순정 /etc/rc.d/rc.local 이 매 부팅마다 실행해요.
  4) 재시동
     - 이후에는 SD카드도 셸도 필요 없어요. 폰을 USB로 꽂고 「미디어」를 누르면 AA가 떠요.
     - 바로 켜보려면: /rw_data/aahu/start-aa.sh &

※ 「SD카드 꽂으면 자동 설치」는 안 돼요. 순정이 SD/USB 에서 자동 실행하는 건
   서명된 업데이트(AppUpgrade)뿐이고, 서명 없는 파일을 자동 실행시키는 건
   서명 검증 우회라 하지 않아요. 그래서 위 1회 설치가 필요해요.

쓰는 법
- 안드로이드 폰(Android Auto 앱 있음)을 USB로 연결 → 홈의 「미디어」를 누르면 AA 화면이 떠요.
- 소리: 음악은 블루투스로 그대로 연결해서 들어요. 길안내 음성은 AA로 받아서 차 스피커로 내요.
- AA 화면 왼쪽 위 나가기 → 순정 미디어 화면으로 돌아가요.
- 폰 쪽 준비: Android Auto 개발자 설정 「알 수 없는 출처」 켜기.

끄기 / 지우기
- 잠깐 끄기: SD카드의 AA_INSTALL 폴더에 disable 이라는 빈 파일을 만들고 다시 시동
  (또는 차에서 touch /rw_data/aahu/disable)
- 완전히 지우기: sh /rw_data/aahu/uninstall.sh

설정·기록
- 설정: /rw_data/aahu/aahu.conf.example 을 aahu.conf 로 복사해서 고쳐요
  (터치 장치, 화면 크기, 소리 장치, 영상 재생 명령).
- 기록: /rw_data/aahu/aahu.log (1MB가 넘으면 aahu.log.old 로 넘어가요)

차에서 처음 확인할 것
1. 로그에 터치 패널 이름이 있는지, 터치가 맞는 자리에 찍히는지 (아니면 AAHU_TOUCH/AAHU_SCREEN 조정)
2. 영상이 부드러운지 (소프트웨어 디코드라 느리면 AAHU_VIDEO 로 하드웨어 디코드 시험)
3. 길안내 음성이 스피커로 나오는지 (아니면 AAHU_VOICE_DEV 조정)

USB 안전
- aahu 는 안드로이드 폰 제조사(삼성·구글·LG 등) 장치에만, 꽂힐 때 한 번만 연결 요청을 보내요.
  아이폰·USB 메모리·차 내부 USB 장치는 건드리지 않아요.

라이선스: 프로토콜 부분은 aasdk(GPLv3)를 참고했어요. 개인 차량용으로만 쓰고 배포하지 않아요.
