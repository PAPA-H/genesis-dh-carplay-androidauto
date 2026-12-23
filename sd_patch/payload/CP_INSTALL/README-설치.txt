DH 순정 헤드유닛 Apple CarPlay (dhcp) 설치 묶음
================================================

필요한 것
- CarLinkit 동글 (CPC200-CCPA 계열, USB VID 1314). 콘솔 USB에 꽂아요.
- iPhone (무선 CarPlay). 동글과 wifi/블루투스로 처음 한 번 페어링해요.
- 이 내비 SD카드 (차의 내비 슬롯에 꽂는 카드).

무엇을 바꾸나
- 순정 펌웨어·서명된 파일은 건드리지 않아요.
- /rw_data/dhcp 폴더(쓰기 가능한 영역)에 파일을 복사하고,
  /home/meego/myip.sh 끝에 시작 줄을 추가해요.
  (순정 /etc/rc.d/rc.local 이 부팅마다 myip.sh 를 실행해요.)
- 이 SD카드의 순정 파일은 그대로예요. AppUpgrade 와 CP_INSTALL 만 추가했어요.
- 서명·암호화된 순정 업데이트(.lge.upgrade.xml)는 읽지도 바꾸지도 않아요.

설치 방법 (암호·셸 필요 없음 — 순정이 제공하는 Update 경로 사용)
------------------------------------------------------------
이 방식은 순정 소프트웨어가 설계상 열어 둔 길이에요. 순정 UIStateManager 가
SD카드 루트의 AppUpgrade 파일을 /tmp/AppUpgrade 로 복사해 root 권한으로 실행해요
(순정 sudoers 가 meego 계정에게 암호 없이 /tmp/AppUpgrade 실행을 허용함).
그래서 meego 암호도, 엔지니어링 콘솔도 필요 없어요. 서명 검증 우회가 아니에요.

  1) 이 SD카드를 차의 내비 슬롯에 꽂아요 (차에서는 /navi 로 연결돼요).
  2) 홈 > 설정(Settings) > 시스템 정보(System Info) > 업데이트(Update) 를 눌러요.
     - SD카드를 꽂으면 뜨는 업데이트 팝업에서 진행해도 돼요.
     - 순정이 SD 루트의 AppUpgrade 를 root 로 실행하고, AppUpgrade 가
       CP_INSTALL/install.sh 를 돌려 /rw_data/dhcp 에 설치해요.
  3) 재시동해요.
     - 이후에는 SD카드도 셸도 필요 없어요. 부팅마다 자동 실행돼요.

설치 확인
- SD카드 루트에 cp-appupgrade.log 가 생기고 "install.sh OK" 가 보이면 성공이에요.
- 차 안에서는 /rw_data/cp-appupgrade.log 와 /rw_data/dhcp/dhcp.log 로도 확인해요.

※ 혹시 Update 가 이 AppUpgrade 를 실행하지 않으면 (펌웨어 버전에 따라 업데이트
   파일 버전 검사를 더 하는 경우), 엔지니어링 모드에서 셸을 열어 아래를 한 번
   실행하는 방법도 있어요:
       sh /navi/CP_INSTALL/install.sh
   (엔지니어링 모드: 설정 > 일반 에서 스크롤 화살표 큐를 약 1초 길게 누름 →
    Console On → ttyPCH2 115200bps 셸. 이 길은 meego 암호가 필요해요.)

동작 방식
- 동글이 iPhone과 무선으로 연결되고 Apple 인증(MFi)을 맡아요.
- dhcp 는 순정 GPU 하드웨어 디코더(vaapi/emgd)로 화면을 그리고,
  소리·터치·핸들 버튼·마이크를 순정으로 처리해요.
- ※ 유선 CarPlay 는 이 차의 USB 배선(Role Switch 없음) 때문에 물리적으로 안 돼요.
  그래서 동글로 무선 연결하는 방식만 가능해요.

쓰는 법
- 동글을 콘솔 USB에 꽂아요 → 처음엔 iPhone 설정 > 일반 > CarPlay 에서 동글을 페어링해요.
- 홈의 「미디어」를 누르면 CarPlay 화면이 떠요. 다른 순정 앱을 누르면 CarPlay 는 비켜요.
- 소리: 기본은 USB 오버레이(0x70 믹스)로 AUX/FM 라디오와 동시 출력되며, 볼륨은 화면 우측 상단 [ - | CP | + ]로 조절해요.
  차량 순정 블루투스로 직결해 물리 볼륨 노브·핸들 버튼으로 조절하려면 아이폰을 차 블루투스에 연결하고 오디오 소스를 BT로 둔 뒤 dhcp.conf 에 DHCP_BT_AUDIO=1 을 설정해요.

설정 바꾸기
- /rw_data/dhcp/dhcp.conf.example 를 dhcp.conf 로 복사해서 고쳐요
  (터치 장치, 화면 크기, 영상 명령, 소리 장치 등).
- 로그: /rw_data/dhcp/dhcp.log

끄기 / 지우기
- 잠깐 끄기: touch /rw_data/dhcp/disable  (또는 SD카드 CP_INSTALL 폴더에 disable 파일)
- 완전 제거: sh /rw_data/dhcp/uninstall.sh
