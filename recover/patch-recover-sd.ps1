# Genesis DH 9.2" - Install Factory Stock Recovery AppUpgrade onto Navigation SD Card
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$src = Join-Path $here 'AppUpgrade'
if (-not (Test-Path $src)) {
    Write-Host "[ERROR] AppUpgrade 파일이 없습니다: $src" -ForegroundColor Red
    exit 1
}

Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host "  제네시스 DH 완전 순정 복원 (Recover) SD카드 준비 도구" -ForegroundColor Cyan
Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host ""
Write-Host "차량 내비게이션 SD카드를 PC에 꽂아 주세요."
Write-Host ""

$cands = @()
Get-PSDrive -PSProvider FileSystem | ForEach-Object {
    $root = $_.Root
    if ($root -ne 'C:\' -and ((Test-Path (Join-Path $root '.ver')) -or (Test-Path (Join-Path $root 'Bin\AppNavi')))) {
        $cands += $root
    }
}

$target = ""
if ($cands.Count -eq 1) {
    $target = $cands[0]
    Write-Host "순정 내비 SD카드 자동 감지: $target" -ForegroundColor Green
} elseif ($cands.Count -gt 1) {
    Write-Host "감지된 SD카드 목록: $($cands -join ', ')" -ForegroundColor Yellow
}

$inp = Read-Host "대상 SD카드 드라이브 문자를 입력하세요 (예: E) [기본: $($target.TrimEnd('\'))]"
if ([string]::IsNullOrWhiteSpace($inp)) {
    if ([string]::IsNullOrWhiteSpace($target)) {
        Write-Host "[ERROR] 드라이브를 지정하지 않았습니다." -ForegroundColor Red
        exit 1
    }
} else {
    $drv = $inp.Trim().TrimEnd(':','\').ToUpper()
    $target = "${drv}:\"
}

if (-not (Test-Path $target)) {
    Write-Host "[ERROR] 드라이브를 찾을 수 없습니다: $target" -ForegroundColor Red
    exit 1
}
if ($target -eq 'C:\') {
    Write-Host "[ERROR] C:\ 드라이브는 선택할 수 없습니다." -ForegroundColor Red
    exit 1
}

Write-Host ""
Write-Host "대상: $target" -ForegroundColor Yellow
Write-Host "작업: 기존 패치 폴더(AA_INSTALL/CP_INSTALL/WC_INSTALL/IM_INSTALL)를 제거하고"
Write-Host "      완전 순정 복원용 AppUpgrade를 복사합니다. (순정 지도/파일은 건드리지 않습니다)"
$ok = Read-Host "진행할까요? (Y/N)"
if ($ok -notmatch '^[Yy]') {
    Write-Host "취소되었습니다."
    exit 0
}

foreach ($d in @('AA_INSTALL', 'CP_INSTALL', 'WC_INSTALL', 'IM_INSTALL')) {
    $p = Join-Path $target $d
    if (Test-Path $p) {
        Remove-Item -Recurse -Force $p
        Write-Host "  제거됨: $p"
    }
}

$dst = Join-Path $target 'AppUpgrade'
Copy-Item -Path $src -Destination $dst -Force
Write-Host "  복사됨: $dst" -ForegroundColor Green

Write-Host ""
Write-Host "==========================================================" -ForegroundColor Green
Write-Host "  [PASS] 순정 복원 SD카드 준비 완료!" -ForegroundColor Green
Write-Host "==========================================================" -ForegroundColor Green
Write-Host "1. PC에서 SD카드를 안전하게 제거한 뒤 차량에 꽂으세요."
Write-Host "2. 차량 화면에서 [홈] -> [설정] -> [시스템 정보] -> [업데이트] 를 1회 누르세요."
Write-Host "3. 초록색 'DH FACTORY STOCK RESTORED OK!' 표시 후 재부팅하면"
Write-Host "   차량 내부 패치와 SD카드 AppUpgrade까지 모두 제거되어 100% 순정으로 돌아갑니다."
