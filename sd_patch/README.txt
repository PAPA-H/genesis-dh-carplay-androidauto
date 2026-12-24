제네시스 DH 9.2" 무선 CarPlay + 유선 Android Auto SD카드 자동 패처 (최종 검증판)
=================================================================================

[필수] 안전한 보관 위치
- 이 sd_patch 폴더를 반드시 Downloads\NaU\ 바깥(예: 내 문서\DH_CarPlay_Patch 또는 바탕화면)
  으로 복사해 보관하세요.
- 현대/제네시스 내비게이션 업데이터(NaU)가 다음 업데이트를 받을 때 Downloads\NaU\ 내부를
  비우거나 덮어쓸 수 있습니다.
- sd_patch 폴더 하나만 있으면 WSL·Python 없이 일반 Windows PC에서 바로 실행됩니다.

---------------------------------------------------------------------------------
[1] 다음 내비게이션 업데이트 시 패치 절차
---------------------------------------------------------------------------------
1) 평소처럼 공식 내비게이션 업데이터(NaU)로 SD카드에 최신 지도/펌웨어를 받습니다.
   (펌웨어 변경이 포함된 업데이트라면, 먼저 순정 SD카드 상태로 차량 업데이트를 1회 완료하세요.)
2) SD카드를 PC에 꽂고 Patch-SD.cmd 를 더블클릭합니다.
3) 자동 감지된 내비 SD카드(예: E:\)를 확인하고 [1] 패치 적용을 선택합니다.
   - MBR 파티션(Offset > 0, MbrType 11/12) 및 여유 공간을 자동 검사합니다.
   - 새 업데이트의 순정 AppUpgrade(ELF)는 AppUpgrade.stock.bak 으로 자동 백업됩니다.
   - AppUpgrade, CP_INSTALL(13개), AA_INSTALL(15개), IM_INSTALL(9개) 복사 후 전체 MD5를 자동 검증합니다.
   ※ 만약 "Superfloppy (Offset=0)" 또는 "MbrType/GPT 오류" 경고가 뜨면:
      차량이 SD카드 자체를 마운트하지 못합니다.
      정상 SD카드(또는 PC 다운로드 폴더)와 함께 [4] 또는 Compare-Fix-SD.cmd 를 실행해
      정식 MBR + Partition 1 (Offset 4MB) + FAT32(16KB 클러스터)로 재구성하세요.
4) Windows 작업 표시줄에서 '하드웨어 안전하게 제거' 후 SD카드를 분리합니다.
5) 차량 내비 슬롯 삽입 -> 홈 > 설정 > 시스템 정보 > 업데이트 (1회 실행) -> 재시동.

---------------------------------------------------------------------------------
[2] 차량 내 사용 방법
---------------------------------------------------------------------------------
- 전환 버튼: 폰(Android Auto) 또는 CarLinkit 동글(CarPlay)이 연결되면
  상단 상태바 왼쪽(순정 홈 버튼 오른쪽 옆)에 순정 디자인의 Android Auto / CarPlay 아이콘 버튼이
  나타납니다 (동글 없는 아이폰 USB 직결 시에는 미러링 아이콘 버튼도 함께 사용 가능).
  * 어느 화면(홈/내비/라디오/미디어)에서든 이 버튼 1회 터치로 전환됩니다.
  * 기존처럼 미디어 -> 블루투스 오디오 / 자연의 소리 진입도 함께 동작합니다.
- 순정 화면 복귀:
  * 콘솔 물리 버튼(HOME, NAVI, RADIO, MAP 등) 누르기
  * 후진 기어(AppCamera 후방카메라) 진입 시 최우선으로 자동 양보
  * AA / CarPlay 화면 내 '나가기(차량 아이콘)' 터치
- Android Auto (유선, 동글 미사용):
  * CarLinkit 동글을 빼고 안드로이드 폰을 콘솔 USB에 직접 연결
  * 폰 Android Auto 앱 -> 설정 -> 맨 아래 '버전' 10회 탭 -> 개발자 설정 -> '알 수 없는 출처' 체크
  * 음악 소리는 차량 순정 블루투스로 연결 (안내 음성은 AA 경유)
- CarPlay (무선, CarLinkit CPC200-CCPA 동글 전용):
  * 콘솔 USB에 CarLinkit 동글 연결 -> iPhone 설정 > 일반 > CarPlay 페어링
  * 주의: 안드로이드 폰은 CarLinkit 동글 블루투스에 페어링하지 마세요 (카링킷은 카플레이 전용).
  * 동글 탈착 시 약 12초 내 자동 전환되어 재시동 없이 AA <-> CarPlay 전환 가능.

---------------------------------------------------------------------------------
[3] 진단 로그 / 끄기 / 순정 복원
---------------------------------------------------------------------------------
- 차량 진단 로그(SD카드 루트 자동 생성):
  * cp-appupgrade.log : 설치 성공/실패 기록 ("install.sh OK" 확인)
  * dh-hwinfo.log     : 실차 커널·터치스크린(event0)·사운드·GStreamer 목록
  * diag-logs.txt     : 업데이트 재실행 시 차량 내부 aahu/dhcp/dh-ui.log 최근 120줄 자동 덤프
- 개별 임시 비활성화: SD카드의 CP_INSTALL\disable 또는 AA_INSTALL\disable 빈 파일 생성
- SD카드 순정 복원: Patch-SD.cmd -> [2] 순정 복원
- 차량 완전 제거: 엔지니어링 콘솔에서 sh /rw_data/dhcp/uninstall.sh / sh /rw_data/aahu/uninstall.sh

[CLI 직접 실행 예시]
  Patch-SD.cmd -Target E -Action apply
  Patch-SD.cmd -Target E -Action verify
  Patch-SD.cmd -Target E -Action restore
  Compare-Fix-SD.cmd -Good F -Target E -Action compare
  Compare-Fix-SD.cmd -Good F -Target E -Action rebuild
