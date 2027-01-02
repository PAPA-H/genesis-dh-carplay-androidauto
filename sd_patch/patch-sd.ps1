param(
    [string]$Target,
    [ValidateSet('menu', 'apply', 'restore', 'verify')]
    [string]$Action = 'menu',
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$PayloadDir = Join-Path $ScriptDir 'payload'

function Write-Title($msg) {
    Write-Host ""
    Write-Host "============================================================" -ForegroundColor Cyan
    Write-Host "  $msg" -ForegroundColor Cyan
    Write-Host "============================================================" -ForegroundColor Cyan
}

function Write-Ok($msg)   { Write-Host "  [OK]   $msg" -ForegroundColor Green }
function Write-Warn($msg) { Write-Host "  [WARN] $msg" -ForegroundColor Yellow }
function Write-Err($msg)  { Write-Host "  [FAIL] $msg" -ForegroundColor Red }

function Get-Md5Lower([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm MD5).Hash.ToLowerInvariant()
}

function Test-IsElf([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    $fs = [System.IO.File]::OpenRead($Path)
    try {
        if ($fs.Length -lt 4) { return $false }
        $buf = New-Object byte[] 4
        $null = $fs.Read($buf, 0, 4)
        return ($buf[0] -eq 0x7F -and $buf[1] -eq 0x45 -and $buf[2] -eq 0x4C -and $buf[3] -eq 0x46)
    } finally {
        $fs.Dispose()
    }
}

function Test-BundleMd5([string]$BundlePath, [string]$Label) {
    $sumFile = Join-Path $BundlePath 'MD5SUMS'
    if (-not (Test-Path -LiteralPath $sumFile -PathType Leaf)) {
        Write-Err "$Label : MD5SUMS 파일이 없습니다 ($sumFile)"
        return $false
    }
    $allOk = $true
    $count = 0
    foreach ($line in (Get-Content -LiteralPath $sumFile)) {
        $trim = $line.Trim()
        if (-not $trim) { continue }
        $parts = $trim -split '\s+', 2
        if ($parts.Count -lt 2) { continue }
        $expected = $parts[0].ToLowerInvariant()
        $rel = $parts[1].Trim()
        $full = Join-Path $BundlePath $rel
        if (-not (Test-Path -LiteralPath $full -PathType Leaf)) {
            Write-Err "$Label/$rel : 파일 없음"
            $allOk = $false
            continue
        }
        $actual = Get-Md5Lower $full
        if ($actual -ne $expected) {
            Write-Err "$Label/$rel : MD5 불일치 (기대=$expected, 실제=$actual)"
            $allOk = $false
        } else {
            $count++
        }
    }
    if ($allOk) {
        Write-Ok "$Label : $count 개 파일 MD5 일치"
    }
    return $allOk
}

function Test-NoCrlf([string]$Dir) {
    $files = Get-ChildItem -LiteralPath $Dir -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Extension -in @('.sh', '.py', '.example') }
    foreach ($f in $files) {
        $bytes = [System.IO.File]::ReadAllBytes($f.FullName)
        if ($bytes -contains 13) {
            Write-Err "CRLF(윈도우 줄바꿈) 감지: $($f.FullName)"
            return $false
        }
    }
    return $true
}

function Test-PayloadIntegrity {
    Write-Host "`n[사전 점검] 패치 원본(payload) 무결성 확인 중..."
    $appSrc = Join-Path $PayloadDir 'AppUpgrade'
    if (-not (Test-Path -LiteralPath $appSrc -PathType Leaf)) {
        Write-Err "payload\AppUpgrade 파일이 없습니다."
        return $false
    }
    if (([System.IO.File]::ReadAllBytes($appSrc)) -contains 13) {
        Write-Err "payload\AppUpgrade 에 CRLF가 포함되어 있습니다."
        return $false
    }
    $ok1 = Test-BundleMd5 (Join-Path $PayloadDir 'CP_INSTALL') 'payload/CP_INSTALL'
    $ok2 = Test-BundleMd5 (Join-Path $PayloadDir 'AA_INSTALL') 'payload/AA_INSTALL'
    $okWC = $true
    $wcSrc = Join-Path $PayloadDir 'WC_INSTALL'
    if (Test-Path -LiteralPath $wcSrc -PathType Container) {
        $okWC = Test-BundleMd5 $wcSrc 'payload/WC_INSTALL'
    }
    $ok3 = Test-NoCrlf $PayloadDir
    if ($ok1 -and $ok2 -and $okWC -and $ok3) {
        Write-Ok "payload/AppUpgrade LF 및 전체 번들 무결성 통과"
        return $true
    }
    return $false
}

function Normalize-TargetRoot([string]$Raw) {
    $t = $Raw.Trim().Trim('"')
    if ($t -match '^[A-Za-z]$') { return ($t.ToUpper() + ':\') }
    if ($t -match '^[A-Za-z]:$') { return ($t.ToUpper() + '\') }
    return $t.TrimEnd('\') + '\'
}

function Test-IsNaviTarget([string]$Root) {
    return (Test-Path -LiteralPath (Join-Path $Root '.lge.upgrade.xml')) -or
           (Test-Path -LiteralPath (Join-Path $Root 'GENESIS_DH_2014_DIS_Bluelink.ver'))
}

function Find-NaviDrives {
    $found = @()
    foreach ($drv in [System.IO.DriveInfo]::GetDrives()) {
        if ($drv.Name -eq 'C:\') { continue }
        if (-not $drv.IsReady) { continue }
        try {
            if (Test-IsNaviTarget $drv.Name) {
                $status = '순정'
                if ((Test-Path -LiteralPath (Join-Path $drv.Name 'CP_INSTALL')) -or
                    (Test-Path -LiteralPath (Join-Path $drv.Name 'AA_INSTALL'))) {
                    $status = '패치됨'
                }
                $found += [PSCustomObject]@{
                    Root   = $drv.Name
                    Label  = $drv.VolumeLabel
                    Format = $drv.DriveFormat
                    FreeMB = [math]::Round($drv.AvailableFreeSpace / 1MB, 1)
                    Status = $status
                }
            }
        } catch {
            # Ignore unreadable drives
        }
    }
    return $found
}

function Resolve-TargetRoot {
    if ($Target) {
        $root = Normalize-TargetRoot $Target
        if (-not (Test-Path -LiteralPath $root -PathType Container)) {
            throw "대상 경로를 찾을 수 없습니다: $root"
        }
        return $root
    }

    $candidates = @(Find-NaviDrives)
    if ($candidates.Count -eq 1) {
        $c = $candidates[0]
        Write-Host "`n감지된 내비게이션 SD카드:" -ForegroundColor Green
        Write-Host ("  {0}  [라벨: {1}, {2}, 여유 {3} MB, 상태: {4}]" -f $c.Root, $c.Label, $c.Format, $c.FreeMB, $c.Status)
        $ans = Read-Host "이 드라이브($($c.Root))를 사용할까요? (Enter=예 / 다른 드라이브 문자 입력)"
        if ([string]::IsNullOrWhiteSpace($ans)) { return $c.Root }
        return (Normalize-TargetRoot $ans)
    } elseif ($candidates.Count -gt 1) {
        Write-Host "`n감지된 내비게이션 SD카드 목록:" -ForegroundColor Green
        for ($i = 0; $i -lt $candidates.Count; $i++) {
            $c = $candidates[$i]
            Write-Host ("  [{0}] {1}  [라벨: {2}, {3}, 여유 {4} MB, 상태: {5}]" -f ($i + 1), $c.Root, $c.Label, $c.Format, $c.FreeMB, $c.Status)
        }
        $sel = Read-Host "번호 또는 드라이브 문자(예: E)를 입력하세요"
        if ($sel -match '^\d+$' -and [int]$sel -ge 1 -and [int]$sel -le $candidates.Count) {
            return $candidates[[int]$sel - 1].Root
        }
        return (Normalize-TargetRoot $sel)
    } else {
        Write-Warn "자동으로 제네시스 DH 내비게이션 SD카드를 찾지 못했습니다."
        $sel = Read-Host "대상 드라이브 문자(예: E)를 직접 입력하세요 (취소: Enter)"
        if ([string]::IsNullOrWhiteSpace($sel)) { return $null }
        return (Normalize-TargetRoot $sel)
    }
}

function Assert-SafeTarget([string]$Root) {
    if ($Root -match '^[Cc]:\\$') {
        throw "안전 차단: 시스템 드라이브(C:\)에는 적용할 수 없습니다."
    }
    if (-not (Test-Path -LiteralPath $Root -PathType Container)) {
        throw "대상 경로가 존재하지 않습니다: $Root"
    }
    if (-not (Test-IsNaviTarget $Root) -and -not $Force) {
        Write-Warn "$Root 에서 .lge.upgrade.xml 또는 GENESIS_DH_2014_DIS_Bluelink.ver 를 찾지 못했습니다."
        $confirm = Read-Host "정말 제네시스 DH 내비 SD카드가 맞습니까? 계속하려면 YES 입력"
        if ($confirm -ne 'YES') {
            throw "사용자가 작업을 취소했습니다."
        }
    }
}

function Test-DrivePartition([string]$Root) {
    if ($Root -notmatch '^[A-Za-z]:\\$') { return $true }
    $dl = $Root.Substring(0, 1)
    try {
        $part = Get-Partition -DriveLetter $dl -ErrorAction Stop
        $disk = Get-Disk -Number $part.DiskNumber -ErrorAction Stop
        if ($disk.PartitionStyle -ne 'MBR') {
            Write-Err "파티션 형식이 $($disk.PartitionStyle) 입니다! 제네시스 DH 차량은 MBR(FAT32)만 인식합니다."
            return $false
        }
        if ($part.Offset -eq 0) {
            Write-Err "MBR 파티션 테이블이 없는 Superfloppy 상태(Offset=0, MbrType=$($part.MbrType)) -> 차량 인식 불가!"
            Write-Warn "Compare-Fix-SD.cmd 를 실행해 정상 MBR 파티션(Offset=4MB, FAT32 16KB)으로 재구성하세요."
            return $false
        }
        if ($part.MbrType -notin @(11, 12)) {
            Write-Err "MBR 파티션 타입이 잘못되었습니다: MbrType=$($part.MbrType) ($($part.Type)) -> 차량 인식 불가!"
            Write-Warn "관리자 PowerShell 에서 다음 1줄을 실행해 데이터 손실 없이 고칠 수 있습니다:"
            Write-Host "    Set-Partition -DriveLetter $dl -MbrType 12" -ForegroundColor Yellow
            return $false
        }
        Write-Ok "파티션 형식 정상: MBR / Offset=$($part.Offset/1024)KB / MbrType=$($part.MbrType) ($($part.Type))"
        return $true
    } catch {
        Write-Warn "파티션 타입(MBR/FAT32) 조회 생략: $($_.Exception.Message)"
        return $true
    }
}

function Invoke-Verify([string]$Root) {
    Write-Host "`n[검증] 대상: $Root" -ForegroundColor Cyan
    $appDst = Join-Path $Root 'AppUpgrade'
    $bakDst = Join-Path $Root 'AppUpgrade.stock.bak'
    $cpDst  = Join-Path $Root 'CP_INSTALL'
    $aaDst  = Join-Path $Root 'AA_INSTALL'
    $imDst  = Join-Path $Root 'IM_INSTALL'
    $appSrc = Join-Path $PayloadDir 'AppUpgrade'

    $partOk = Test-DrivePartition $Root

    if (Test-IsNaviTarget $Root) {
        $verFile = Join-Path $Root 'GENESIS_DH_2014_DIS_Bluelink.ver'
        if (Test-Path -LiteralPath $verFile) {
            $head = (Get-Content -LiteralPath $verFile -TotalCount 1)
            Write-Ok "내비게이션 버전 파일 확인: $head"
        } else {
            Write-Ok ".lge.upgrade.xml 확인됨"
        }
    } else {
        Write-Warn "내비게이션 식별 파일(.lge.upgrade.xml / .ver) 없음"
    }

    $ok = $partOk
    if (Test-Path -LiteralPath $appDst -PathType Leaf) {
        if (Test-IsElf $appDst) {
            Write-Warn "AppUpgrade: 현재 순정 LG 바이너리(ELF, $((Get-Item -LiteralPath $appDst).Length) bytes) 상태입니다."
            $ok = $false
        } else {
            $hDst = Get-Md5Lower $appDst
            $hSrc = Get-Md5Lower $appSrc
            if ($hDst -eq $hSrc) {
                Write-Ok "AppUpgrade: 최신 CarPlay+AA 부트스트랩 일치 ($hDst)"
            } else {
                Write-Warn "AppUpgrade: 패치 스크립트지만 payload와 MD5가 다름 (SD=$hDst, payload=$hSrc)"
                $ok = $false
            }
        }
    } else {
        Write-Err "AppUpgrade 파일 없음"
        $ok = $false
    }

    if (Test-Path -LiteralPath $bakDst -PathType Leaf) {
        if (Test-IsElf $bakDst) {
            Write-Ok "AppUpgrade.stock.bak: 순정 ELF 백업 정상 ($((Get-Item -LiteralPath $bakDst).Length) bytes)"
        } else {
            Write-Warn "AppUpgrade.stock.bak 존재하나 ELF 바이너리가 아닙니다."
        }
    } else {
        Write-Warn "AppUpgrade.stock.bak 없음"
    }

    if (Test-Path -LiteralPath $cpDst -PathType Container) {
        if (-not (Test-BundleMd5 $cpDst 'SD/CP_INSTALL')) { $ok = $false }
    } else {
        Write-Warn "CP_INSTALL 폴더 없음"
        $ok = $false
    }

    if (Test-Path -LiteralPath $aaDst -PathType Container) {
        if (-not (Test-BundleMd5 $aaDst 'SD/AA_INSTALL')) { $ok = $false }
    } else {
        Write-Warn "AA_INSTALL 폴더 없음"
        $ok = $false
    }

    $wcDst = Join-Path $Root 'WC_INSTALL'
    if (Test-Path -LiteralPath (Join-Path $PayloadDir 'WC_INSTALL') -PathType Container) {
        if (Test-Path -LiteralPath $wcDst -PathType Container) {
            if (-not (Test-BundleMd5 $wcDst 'SD/WC_INSTALL')) { $ok = $false }
        } else {
            Write-Warn "WC_INSTALL 폴더 없음"
            $ok = $false
        }
    }

    foreach ($logName in @('cp-appupgrade.log', 'dh-hwinfo.log', 'diag-logs.txt')) {
        $lp = Join-Path $Root $logName
        if (Test-Path -LiteralPath $lp -PathType Leaf) {
            Write-Ok "차량 진단/설치 로그 발견: $lp ($((Get-Item -LiteralPath $lp).Length) bytes)"
        }
    }

    if ($ok) {
        Write-Host "`n>>> 검증 결과: SD카드 패치 정상 (PASS) <<<" -ForegroundColor Green
    } else {
        Write-Host "`n>>> 검증 결과: 미적용 또는 불일치 항목 있음 <<<" -ForegroundColor Yellow
    }
    return $ok
}

function Invoke-Apply([string]$Root) {
    Assert-SafeTarget $Root
    if (-not (Test-PayloadIntegrity)) {
        throw "패치 원본(payload) 검증 실패. 작업을 중단합니다."
    }

    # Check free space when target is a drive root
    if ($Root -match '^[A-Za-z]:\\$') {
        $drv = [System.IO.DriveInfo]::new($Root.Substring(0, 1))
        $freeMB = [math]::Round($drv.AvailableFreeSpace / 1MB, 1)
        Write-Host "`n[공간 확인] $Root 여유 공간: $freeMB MB ($($drv.DriveFormat))"
        if ($drv.AvailableFreeSpace -lt 10MB) {
            throw "SD카드 여유 공간이 10 MB 미만입니다 ($freeMB MB)."
        }
    }

    $appDst = Join-Path $Root 'AppUpgrade'
    $bakDst = Join-Path $Root 'AppUpgrade.stock.bak'
    $cpDst  = Join-Path $Root 'CP_INSTALL'
    $aaDst  = Join-Path $Root 'AA_INSTALL'
    $wcDst  = Join-Path $Root 'WC_INSTALL'
    $imDst  = Join-Path $Root 'IM_INSTALL'

    Write-Host "`n[1/3] 순정 AppUpgrade 백업 처리..."
    if (Test-Path -LiteralPath $appDst -PathType Leaf) {
        if (Test-IsElf $appDst) {
            Copy-Item -LiteralPath $appDst -Destination $bakDst -Force
            Write-Ok "새 순정 ELF AppUpgrade -> AppUpgrade.stock.bak 백업 완료"
        } elseif (Test-Path -LiteralPath $bakDst -PathType Leaf) {
            Write-Ok "이미 패치된 상태입니다. 기존 AppUpgrade.stock.bak 백업을 그대로 보존합니다."
        } else {
            Write-Warn "기존 AppUpgrade가 순정 ELF가 아니며 백업도 없습니다. 덮어씁니다."
        }
    } else {
        Write-Warn "대상에 기존 AppUpgrade가 없습니다. 부트스트랩을 새로 배치합니다."
    }

    Write-Host "`n[2/3] AppUpgrade, CP_INSTALL, AA_INSTALL, WC_INSTALL 복사 중..."
    Copy-Item -LiteralPath (Join-Path $PayloadDir 'AppUpgrade') -Destination $appDst -Force
    if (Test-Path -LiteralPath $cpDst) { Remove-Item -LiteralPath $cpDst -Recurse -Force }
    if (Test-Path -LiteralPath $aaDst) { Remove-Item -LiteralPath $aaDst -Recurse -Force }
    if (Test-Path -LiteralPath $imDst) { Remove-Item -LiteralPath $imDst -Recurse -Force }
    # Preserve user-placed WC_INSTALL\mfi and user opt-in/config files safely via try/finally
    $savedWc = Join-Path $env:TEMP ("dh_wc_keep_" + $PID)
    $hasSavedWc = $false
    foreach ($keep in @('mfi', 'wc.conf', 'disable', 'enable', 'enable-wc', 'enable.txt', 'enable-wc.txt')) {
        $kp = Join-Path $wcDst $keep
        if (Test-Path -LiteralPath $kp) {
            if (-not $hasSavedWc) { New-Item -ItemType Directory -Force -Path $savedWc | Out-Null; $hasSavedWc = $true }
            Copy-Item -LiteralPath $kp -Destination (Join-Path $savedWc $keep) -Recurse -Force
        }
    }
    try {
        if (Test-Path -LiteralPath $wcDst) { Remove-Item -LiteralPath $wcDst -Recurse -Force }
        Copy-Item -LiteralPath (Join-Path $PayloadDir 'CP_INSTALL') -Destination $cpDst -Recurse
        Copy-Item -LiteralPath (Join-Path $PayloadDir 'AA_INSTALL') -Destination $aaDst -Recurse
        if (Test-Path -LiteralPath (Join-Path $PayloadDir 'WC_INSTALL') -PathType Container) {
            Copy-Item -LiteralPath (Join-Path $PayloadDir 'WC_INSTALL') -Destination $wcDst -Recurse
        }
    } finally {
        if ($hasSavedWc -and (Test-Path -LiteralPath $savedWc)) {
            if (-not (Test-Path -LiteralPath $wcDst)) { New-Item -ItemType Directory -Force -Path $wcDst | Out-Null }
            Get-ChildItem -LiteralPath $savedWc -Force | ForEach-Object {
                Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $wcDst $_.Name) -Recurse -Force
            }
            Remove-Item -LiteralPath $savedWc -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
    Get-ChildItem -LiteralPath $cpDst,$aaDst,$wcDst -Recurse -Directory -Filter '__pycache__' -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force -ErrorAction SilentlyContinue
    Write-Ok "파일 복사 완료"

    # 유선 CarPlay는 기본이 꺼짐: 메뉴로 실행했을 때 한 번 물어본다 (이미 켰거나 disable 파일이 있으면 묻지 않음)
    $wcOn = $false
    foreach ($n in @('enable', 'enable-wc', 'enable.txt', 'enable-wc.txt')) { if (Test-Path -LiteralPath (Join-Path $wcDst $n)) { $wcOn = $true } }
    if ((-not $wcOn) -and ($Action -eq 'menu') -and (Test-Path -LiteralPath $wcDst) -and (-not (Test-Path -LiteralPath (Join-Path $wcDst 'disable')))) {
        Write-Host ""
        Write-Host "  아이폰을 케이블로 직접 연결하는 [유선 CarPlay]를 켤까요? (무선 동글만 쓰면 N)" -ForegroundColor Yellow
        Write-Host "  켜면 케이블로 연결한 아이폰은 순정 iPod 재생 대신 CarPlay로 열립니다." -ForegroundColor Yellow
        $ans = Read-Host "  Y = 켜기 / N = 끄기"
        if ("$ans".Trim() -match '^(y|Y|ㅛ|예|네)') {
            [System.IO.File]::WriteAllBytes((Join-Path $wcDst 'enable'), (New-Object byte[] 0))
            $wcOn = $true
        }
    }
    if ($wcOn) { Write-Ok "유선 CarPlay: 켜짐" } else { Write-Warn "유선 CarPlay: 꺼짐 (켜려면 WC_INSTALL 폴더에 빈 파일 enable 추가)" }

    Write-Host "`n[3/3] 복사된 SD카드 무결성 검증..."
    $verified = Invoke-Verify $Root
    if (-not $verified) {
        throw "복사 후 MD5 검증에 실패했습니다!"
    }

    Write-Host "`n============================================================" -ForegroundColor Green
    Write-Host "  패치 적용 완료!" -ForegroundColor Green
    Write-Host "  1) Windows에서 '하드웨어 안전하게 제거' 후 SD카드를 분리하세요." -ForegroundColor Green
    Write-Host "  2) 차량 내비 슬롯 삽입 -> 홈 > 설정 > 시스템 정보 > 업데이트" -ForegroundColor Green
    Write-Host "  3) 재시동 후 CarLinkit(CarPlay) / USB 케이블(Android Auto) 사용" -ForegroundColor Green
    if ($wcOn) {
        Write-Host "  4) 유선 CarPlay 첫 연결: 아이폰 잠금을 풀고 케이블 연결 -> '신뢰'와 CarPlay '허용' 누르기" -ForegroundColor Green
    }
    Write-Host "============================================================" -ForegroundColor Green
}

function Invoke-Restore([string]$Root) {
    Assert-SafeTarget $Root
    $appDst = Join-Path $Root 'AppUpgrade'
    $bakDst = Join-Path $Root 'AppUpgrade.stock.bak'
    $cpDst  = Join-Path $Root 'CP_INSTALL'
    $aaDst  = Join-Path $Root 'AA_INSTALL'
    $wcDst  = Join-Path $Root 'WC_INSTALL'
    $imDst  = Join-Path $Root 'IM_INSTALL'

    Write-Host "`n[순정 복원] 대상: $Root" -ForegroundColor Cyan
    if (Test-Path -LiteralPath $bakDst -PathType Leaf) {
        if (-not (Test-IsElf $bakDst)) {
            throw "AppUpgrade.stock.bak 이 순정 ELF 파일이 아닙니다. 안전을 위해 복원을 중단합니다."
        }
        $bakHash = Get-Md5Lower $bakDst
        Copy-Item -LiteralPath $bakDst -Destination $appDst -Force
        if ((Get-Md5Lower $appDst) -ne $bakHash) {
            throw "AppUpgrade 복원 후 해시가 일치하지 않습니다."
        }
        Remove-Item -LiteralPath $bakDst -Force
        Write-Ok "순정 AppUpgrade 복원 완료 ($bakHash)"
    } else {
        Write-Warn "AppUpgrade.stock.bak 이 없어 AppUpgrade 는 복원하지 못했습니다."
    }

    foreach ($item in @($cpDst, $aaDst, $wcDst, $imDst, (Join-Path $Root 'cp-appupgrade.log'), (Join-Path $Root 'dh-hwinfo.log'), (Join-Path $Root 'diag-logs.txt'), (Join-Path $Root 'diag-logs.txt.old'))) {
        if (Test-Path -LiteralPath $item) {
            Remove-Item -LiteralPath $item -Recurse -Force
            Write-Ok "제거 완료: $(Split-Path $item -Leaf)"
        }
    }

    Write-Host "`n>>> SD카드 순정 복원 완료 <<<" -ForegroundColor Green
}

try {
    Write-Title "제네시스 DH 9.2"" CarPlay + Android Auto SD 자동 패처"
    $root = Resolve-TargetRoot
    if (-not $root) {
        Write-Host "취소되었습니다."
        exit 0
    }

    if ($Action -eq 'menu') {
        Write-Host "`n대상 경로: $root" -ForegroundColor White
        Write-Host "  [1] CarPlay + Android Auto 패치 적용 (추천)"
        Write-Host "  [2] SD카드 순정 상태로 복원 (순정 내비 업데이트 실행 전)"
        Write-Host "  [3] SD카드 패치 상태 / 파티션 / MD5 무결성 점검만 하기"
        Write-Host "  [4] 정상 SD카드와 비교 진단 / MBR 재파티셔닝 복구 (Compare-Fix-SD)"
        Write-Host "  [0] 종료"
        $choice = Read-Host "`n번호를 선택하세요"
        switch ($choice) {
            '1' { Invoke-Apply $root }
            '2' { Invoke-Restore $root }
            '3' { $null = Invoke-Verify $root }
            '4' {
                $cmp = Join-Path $ScriptDir 'compare-fix-sd.ps1'
                & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $cmp -Target ($root.Substring(0, 1))
            }
            '0' { Write-Host "종료합니다." }
            default { Write-Err "잘못된 입력입니다: $choice"; exit 1 }
        }
    } elseif ($Action -eq 'apply') {
        Invoke-Apply $root
    } elseif ($Action -eq 'restore') {
        Invoke-Restore $root
    } elseif ($Action -eq 'verify') {
        if (-not (Invoke-Verify $root)) { exit 1 }
    }
} catch {
    Write-Err $_.Exception.Message
    exit 1
}
