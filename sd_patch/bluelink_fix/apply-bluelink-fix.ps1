param(
    [string]$Target,
    [ValidateSet('menu', 'apply', 'apply-diag', 'remove', 'status')]
    [string]$Action = 'menu',
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$SrcOffroute = Join-Path $ScriptDir 'OFFROUTE.txt'

function Write-Ok($m)   { Write-Host "  [OK]   $m" -ForegroundColor Green }
function Write-Warn($m) { Write-Host "  [WARN] $m" -ForegroundColor Yellow }
function Write-Err($m)  { Write-Host "  [FAIL] $m" -ForegroundColor Red }

function Normalize-Root([string]$Raw) {
    $t = $Raw.Trim().Trim('"')
    if ($t -match '^[A-Za-z]$') { return ($t.ToUpper() + ':\') }
    if ($t -match '^[A-Za-z]:$') { return ($t.ToUpper() + '\') }
    return ($t.TrimEnd('\') + '\')
}

function Find-SdRoot([string]$Raw) {
    if ($Raw) {
        return (Normalize-Root $Raw)
    }
    $matches = @()
    $vols = Get-WmiObject Win32_LogicalDisk -ErrorAction SilentlyContinue | Where-Object { $_.DeviceID -match '^[D-Z]:$' }
    foreach ($v in $vols) {
        $root = $v.DeviceID + '\'
        if ((Test-Path (Join-Path $root 'DATA')) -and (Test-Path (Join-Path $root 'BIN\APPNAVI'))) {
            $matches += [PSCustomObject]@{ Root = $root; DriveType = $v.DriveType; Label = $v.VolumeName }
        }
    }
    # Prefer removable drives (DriveType 2) if uniquely found
    $rem = @($matches | Where-Object { $_.DriveType -eq 2 })
    if ($rem.Count -eq 1) { return $rem[0].Root }
    if ($matches.Count -eq 1) { return $matches[0].Root }
    if ($matches.Count -gt 1) {
        Write-Warn "일치하는 드라이브가 여러 개 감지되었습니다 (로컬 백업 디스크 주의):"
        foreach ($m in $matches) {
            $kind = if ($m.DriveType -eq 2) { 'Removable/SD' } else { "Type=$($m.DriveType)" }
            Write-Host "    - $($m.Root) ($kind, Label='$($m.Label)')"
        }
    }
    return $null
}

function Test-ValidSd([string]$Root) {
    if (-not (Test-Path (Join-Path $Root 'DATA'))) {
        Write-Err "DATA 폴더가 없습니다: $Root"
        return $false
    }
    if (-not $Force -and -not (Test-Path (Join-Path $Root 'BIN\APPNAVI'))) {
        Write-Err "BIN\APPNAVI 가 없습니다: $Root (제네시스 DH 순정 내비 SD 카드가 맞는지 확인하세요. 강제 적용은 -Force)"
        return $false
    }
    return $true
}

function Show-Status([string]$Root) {
    $off = Join-Path $Root 'DATA\OFFROUTE.txt'
    $bak = Join-Path $Root 'DATA\OFFROUTE.txt.bak'
    $diag1 = Join-Path $Root 'enable-bluelink-diag'
    $diag2 = Join-Path $Root 'enable-bluelink-diag.txt'
    Write-Host ""
    Write-Host "=== SD Card Status ($Root) ===" -ForegroundColor Cyan
    if (Test-Path $off) {
        $rawTxt = Get-Content -Raw $off -ErrorAction SilentlyContinue
        if ($null -eq $rawTxt) { $rawTxt = '' }
        $txt = $rawTxt.Trim()
        $bytes = [System.IO.File]::ReadAllBytes($off)
        $hasCr = $bytes -contains 13
        Write-Ok "DATA\OFFROUTE.txt 존재: '$txt' (bytes=$($bytes.Length), CRLF=$(if($hasCr){'YES - WARNING'}else{'NO - Pure LF'}))"
    } else {
        Write-Warn "DATA\OFFROUTE.txt 없음 (순정 기본값: 거리 0m -> 이탈 시 센터 생략 후 즉시 로컬 재탐색)"
    }
    if (Test-Path $bak) {
        Write-Host "  [INFO] 기존 백업 존재: DATA\OFFROUTE.txt.bak (제거 시 자동 복원됨)"
    }
    if ((Test-Path $diag1) -or (Test-Path $diag2)) {
        Write-Ok "enable-bluelink-diag 활성 (주행 중 /rw_data/tmu-diag.log 수집 -> 정차 후 업데이트 시 DH_LOGS 복사)"
    } else {
        Write-Host "  [INFO] enable-bluelink-diag 비활성 (기본값: 부하 0)"
    }
}

function Apply-Offroute([string]$Root, [bool]$WithDiag) {
    if (-not (Test-ValidSd $Root)) { throw "유효한 제네시스 DH SD 카드가 아닙니다: $Root" }
    $dst = Join-Path $Root 'DATA\OFFROUTE.txt'
    $bak = Join-Path $Root 'DATA\OFFROUTE.txt.bak'
    $raw = [System.IO.File]::ReadAllBytes($SrcOffroute)
    if ($raw -contains 13) {
        throw "원본 OFFROUTE.txt 에 CR(0x0D)이 포함되어 있습니다."
    }
    if ((Test-Path $dst) -and (-not (Test-Path $bak))) {
        Copy-Item -Force $dst $bak
        Write-Ok "기존 DATA\OFFROUTE.txt 백업 생성: $bak"
    }
    [System.IO.File]::WriteAllBytes($dst, $raw)
    $txtVal = [System.Text.Encoding]::ASCII.GetString($raw).Trim()
    Write-Ok "적용 완료: $dst (내용: '$txtVal', 순수 ASCII LF)"

    $diag = Join-Path $Root 'enable-bluelink-diag'
    if ($WithDiag) {
        [System.IO.File]::WriteAllText($diag, "1`n", (New-Object System.Text.ASCIIEncoding))
        Write-Ok "진단 로거 활성화: $diag (읽기 전용 dbus-monitor, 차량 제어/MOST 호출 0건)"
    }

    Write-Host ""
    Write-Host "============================================================" -ForegroundColor Yellow
    Write-Host "  [권장 차량 설정] 순정 내비 메뉴에서 아래 2가지를 구분해 설정하세요!" -ForegroundColor Yellow
    Write-Host "  1) 주기적 자동 재탐색 (5분 블루링크 재탐색) : ON 유지" -ForegroundColor Green
    Write-Host "  2) 로컬 경로 옵션(추천경로)의 교통정보 반영 : OFF" -ForegroundColor White
    Write-Host "     -> 3G 정상 구간: 블루링크 5분 자동 재탐색 정상 동작" -ForegroundColor Gray
    Write-Host "     -> 3G 음영 구간: 로컬(TPEG) 덮어쓰기 폴백만 차단, 기존 경로 유지" -ForegroundColor Gray
    Write-Host "  (참고: 완전 3G 음영에서 경로 이탈 시 최대 20초 후 로컬 재탐색)" -ForegroundColor Gray
    Write-Host "============================================================" -ForegroundColor Yellow
}

function Remove-Fix([string]$Root) {
    $off = Join-Path $Root 'DATA\OFFROUTE.txt'
    $bak = Join-Path $Root 'DATA\OFFROUTE.txt.bak'
    if (Test-Path $bak) {
        Move-Item -Force $bak $off
        Write-Ok "기존 백업에서 복원 완료: $off"
    } elseif (Test-Path $off) {
        Remove-Item -Force $off
        Write-Ok "삭제 완료: $off (APPNAVI 이탈 설정 순정 복원)"
    } else {
        Write-Host "  [INFO] 이미 없음: $off"
    }
    foreach ($df in @('enable-bluelink-diag', 'enable-bluelink-diag.txt')) {
        $p = Join-Path $Root $df
        if (Test-Path $p) {
            Remove-Item -Force $p
            Write-Ok "삭제 완료: $p"
        }
    }
}

$sd = Find-SdRoot $Target
if (-not $sd) {
    $in = Read-Host "순정 내비 SD 카드 드라이브 문자를 입력하세요 (예: E)"
    if ($in) { $sd = Normalize-Root $in }
}
if (-not $sd -or -not (Test-Path $sd)) {
    Write-Err "유효한 SD 카드 경로를 찾을 수 없습니다."
    exit 1
}

if ($Action -eq 'status') { Show-Status $sd; exit 0 }
if ($Action -eq 'apply') { Apply-Offroute $sd $false; Show-Status $sd; exit 0 }
if ($Action -eq 'apply-diag') { Apply-Offroute $sd $true; Show-Status $sd; exit 0 }
if ($Action -eq 'remove') { Remove-Fix $sd; Show-Status $sd; exit 0 }

Show-Status $sd
Write-Host ""
Write-Host "  [1] Bluelink 경로 유지 패치 적용 (DATA\OFFROUTE.txt = 20/300)"
Write-Host "  [2] 패치 적용 + 3G 음영 정밀 진단 로거 활성화 (enable-bluelink-diag)"
Write-Host "  [3] 패치 제거 / OFFROUTE.txt 순정 복원"
Write-Host "  [4] 종료"
$sel = Read-Host "`n번호를 선택하세요 (1-4)"
switch ($sel) {
    '1' { Apply-Offroute $sd $false; Show-Status $sd }
    '2' { Apply-Offroute $sd $true; Show-Status $sd }
    '3' { Remove-Fix $sd; Show-Status $sd }
    default { Write-Host "종료합니다." }
}
