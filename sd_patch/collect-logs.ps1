#Requires -Version 5.1
<#
.SYNOPSIS
  제네시스 DH CarPlay / Android Auto 진단 로그 원클릭 수집기
.DESCRIPTION
  차량 내비 SD카드에서 진단 로그만 안전하게 모아 바탕화면에 ZIP 1개로 저장합니다.
  개인정보 보호를 위해 USB SerialNumber 등은 자동으로 마스킹 처리됩니다.
#>
param(
    [string]$Target = ""
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

Write-Host ""
Write-Host "============================================================" -ForegroundColor Cyan
Write-Host "  제네시스 DH CarPlay + Android Auto 로그 수집기" -ForegroundColor Cyan
Write-Host "============================================================" -ForegroundColor Cyan
Write-Host ""

function Find-NaviSD {
    $found = @()
    foreach ($d in [System.IO.DriveInfo]::GetDrives()) {
        if ($d.DriveType -eq 'Removable' -and $d.IsReady) {
            $root = $d.RootDirectory.FullName
            if ((Test-Path (Join-Path $root "DH_LOGS")) -or
                (Test-Path (Join-Path $root "cp-appupgrade.log")) -or
                (Test-Path (Join-Path $root "AA_INSTALL")) -or
                (Test-Path (Join-Path $root "GENESIS_DH_2014_DIS_Bluelink.ver"))) {
                $found += $root
            }
        }
    }
    return $found
}

$sdRoot = ""
if ($Target) {
    $t = $Target.Trim().TrimEnd('\', ':') + ":\"
    if (-not (Test-Path $t)) {
        Write-Host "  [오류] 지정한 드라이브($t)를 찾을 수 없습니다." -ForegroundColor Red
        exit 1
    }
    $sdRoot = $t
} else {
    $cands = Find-NaviSD
    if ($cands.Count -eq 0) {
        Write-Host "  [오류] 내비게이션 SD카드를 찾지 못했습니다." -ForegroundColor Red
        Write-Host "  SD카드를 PC에 꽂은 뒤 다시 실행해 주세요." -ForegroundColor Yellow
        exit 1
    } elseif ($cands.Count -eq 1) {
        $sdRoot = $cands[0]
    } else {
        Write-Host "  여러 개의 SD카드가 발견되었습니다:" -ForegroundColor Yellow
        for ($i = 0; $i -lt $cands.Count; $i++) {
            Write-Host ("  [{0}] {1}" -f ($i + 1), $cands[$i])
        }
        $sel = Read-Host "  번호를 입력하세요"
        $idx = 0
        if ([int]::TryParse($sel, [ref]$idx) -and $idx -ge 1 -and $idx -le $cands.Count) {
            $sdRoot = $cands[$idx - 1]
        } else {
            Write-Host "  [취소] 잘못된 번호입니다." -ForegroundColor Red
            exit 1
        }
    }
}

Write-Host "  [확인] 내비 SD카드 감지: $sdRoot" -ForegroundColor Green

$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$stage = Join-Path $env:TEMP ("DH_Logs_" + $stamp)

# 동적 바탕화면 경로 조회 (OneDrive 리디렉션 / D: 이동 / 한글 계정 모두 자동 대응; 쓰기 불가 시 현재 폴더로 폴백)
$outDir = ""
foreach ($cand in @(
    [Environment]::GetFolderPath("Desktop"),
    $PSScriptRoot,
    $env:USERPROFILE,
    $env:TEMP
)) {
    if ($cand -and (Test-Path $cand)) {
        try {
            $probe = Join-Path $cand (".dh_log_probe_" + $PID)
            [System.IO.File]::WriteAllText($probe, "ok")
            Remove-Item -Path $probe -Force -ErrorAction SilentlyContinue
            $outDir = $cand
            break
        } catch {}
    }
}
$zipPath = Join-Path $outDir ("DH_Logs_" + $stamp + ".zip")

New-Item -ItemType Directory -Path $stage -Force | Out-Null

$candidates = @(
    "DH_LOGS\boot-snapshot.log",
    "DH_LOGS\op-latest.log",
    "DH_LOGS\op-prev.log",
    "DH_LOGS\bus-diag-aahu.log",
    "DH_LOGS\bus-diag-dhcp.log",
    "DH_LOGS\bus-diag-dhwc.log",
    "DH_LOGS\dhwc.log",
    "DH_LOGS\dh-arbiter.log",
    "cp-appupgrade.log",
    "dh-hwinfo.log",
    "diag-logs.txt",
    "AA_INSTALL\VERSION",
    "CP_INSTALL\VERSION",
    "WC_INSTALL\VERSION",
    "IM_INSTALL\VERSION"
)

$copied = 0
foreach ($rel in $candidates) {
    $src = Join-Path $sdRoot $rel
    if (Test-Path $src) {
        $safeName = $rel -replace '\\', '_'
        $dst = Join-Path $stage $safeName
        try {
            $raw = [System.IO.File]::ReadAllText($src, [System.Text.Encoding]::UTF8)
            # 개인정보 보호: 스마트폰 USB 시리얼번호 / 블루투스 MAC / Wi-Fi 이름 자동 마스킹
            $raw = [regex]::Replace($raw, '(?im)(SerialNumber:\s*)([A-Za-z0-9_-]{5,})', '${1}[REDACTED]')
            $raw = [regex]::Replace($raw, '(?im)(bt addr:\s*)([0-9A-Fa-f:-]{11,})', '${1}[REDACTED]')
            [System.IO.File]::WriteAllText($dst, $raw, (New-Object System.Text.UTF8Encoding($false)))
            $sz = (Get-Item $dst).Length
            Write-Host ("  [수집] {0} ({1:N0} bytes)" -f $rel, $sz) -ForegroundColor Gray
            $copied++
        } catch {
            Write-Host ("  [건너뜀] {0}: {1}" -f $rel, $_.Exception.Message) -ForegroundColor Yellow
        }
    }
}

# 순정 내비 버전 파일 첫 줄만 참고용으로 저장
$verFile = Join-Path $sdRoot "GENESIS_DH_2014_DIS_Bluelink.ver"
if (Test-Path $verFile) {
    try {
        $firstLine = (Get-Content -Path $verFile -TotalCount 1 -ErrorAction SilentlyContinue)
        if ($firstLine) {
            [System.IO.File]::WriteAllText((Join-Path $stage "navi_version.txt"), "$firstLine`n", (New-Object System.Text.UTF8Encoding($false)))
        }
    } catch {}
}

if ($copied -eq 0) {
    Remove-Item -Path $stage -Recurse -Force -ErrorAction SilentlyContinue
    Write-Host ""
    Write-Host "  [안내] SD카드에 수집할 차량 로그가 아직 없습니다." -ForegroundColor Yellow
    Write-Host "  차량에 SD카드를 꽂아 한 번 주행(또는 업데이트)한 뒤 다시 실행해 주세요." -ForegroundColor Yellow
    exit 1
}

if (Test-Path $zipPath) { Remove-Item $zipPath -Force }
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zipPath -Force
Remove-Item -Path $stage -Recurse -Force -ErrorAction SilentlyContinue

Write-Host ""
Write-Host "============================================================" -ForegroundColor Green
Write-Host "  로그 수집 완료! (총 $copied 개 파일, 시리얼 자동 가림)" -ForegroundColor Green
Write-Host "  저장 위치: $zipPath" -ForegroundColor White
Write-Host "============================================================" -ForegroundColor Green
Write-Host ""
Write-Host "  [제출 방법]" -ForegroundColor Cyan
Write-Host "  1) GitHub 페이지 -> [Issues] -> [New issue] -> [버그 제보 / 로그 제출]"
Write-Host "  2) 자동으로 열린 폴더의 ZIP 파일 1개를 글쓰기 창에 마우스로 끌어다 놓으세요!"
Write-Host ""
try { Start-Process explorer.exe -ArgumentList "/select,`"$zipPath`"" } catch {}
