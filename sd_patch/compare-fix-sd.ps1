param(
    [string]$Good,
    [string]$Target,
    [string]$SourceFolder,
    [ValidateSet('menu', 'compare', 'fix-mbr', 'fix-case', 'rebuild')]
    [string]$Action = 'menu',
    [switch]$SkipPatch
)

$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$PatchScript = Join-Path $ScriptDir 'patch-sd.ps1'

function Write-Title($msg) {
    Write-Host ""
    Write-Host "============================================================" -ForegroundColor Cyan
    Write-Host "  $msg" -ForegroundColor Cyan
    Write-Host "============================================================" -ForegroundColor Cyan
}
function Write-Ok($msg)   { Write-Host "  [OK]   $msg" -ForegroundColor Green }
function Write-Warn($msg) { Write-Host "  [WARN] $msg" -ForegroundColor Yellow }
function Write-Err($msg)  { Write-Host "  [FAIL] $msg" -ForegroundColor Red }

function Normalize-DriveLetter([string]$Raw) {
    $t = $Raw.Trim().Trim('"').TrimEnd('\').TrimEnd(':')
    if ($t -notmatch '^[A-Za-z]$') {
        throw "올바른 드라이브 문자(예: E 또는 F)를 입력하세요: $Raw"
    }
    return $t.ToUpper()
}

function Get-SdCardInfo([string]$DriveLetter) {
    $root = "$DriveLetter`:\"
    if (-not (Test-Path -LiteralPath $root -PathType Container)) {
        throw "드라이브를 찾을 수 없습니다: $root"
    }
    $drv  = [System.IO.DriveInfo]::new($DriveLetter)
    $part = Get-Partition -DriveLetter $DriveLetter -ErrorAction Stop
    $disk = Get-Disk -Number $part.DiskNumber -ErrorAction Stop
    $vol  = Get-Volume -DriveLetter $DriveLetter -ErrorAction Stop
    $verFile = Join-Path $root 'GENESIS_DH_2014_DIS_Bluelink.ver'
    $verLine = if (Test-Path -LiteralPath $verFile) { (Get-Content -LiteralPath $verFile -TotalCount 1) } else { '' }
    $swFile  = Join-Path $root 'swversion\swversion.info'
    $swInfo  = if (Test-Path -LiteralPath $swFile) { (Get-Content -LiteralPath $swFile -TotalCount 1).Trim() } else { '' }

    return [PSCustomObject]@{
        DriveLetter = $DriveLetter
        Root        = $root
        DriveType   = $drv.DriveType.ToString()
        DiskNumber  = $disk.Number
        Model       = $disk.FriendlyName
        Style       = $disk.PartitionStyle.ToString()
        Offset      = [long]$part.Offset
        OffsetKB    = [math]::Round($part.Offset / 1024, 1)
        MbrType     = $part.MbrType
        PartType    = $part.Type
        Active      = $part.IsActive
        FileSystem  = $vol.FileSystem
        AllocBytes  = $vol.AllocationUnitSize
        AllocKB     = [math]::Round($vol.AllocationUnitSize / 1024, 1)
        TotalGB     = [math]::Round($drv.TotalSize / 1GB, 2)
        FreeMB      = [math]::Round($drv.AvailableFreeSpace / 1MB, 1)
        HasNavi     = (Test-Path -LiteralPath (Join-Path $root '.lge.upgrade.xml')) -or (Test-Path -LiteralPath $verFile)
        VerLine     = $verLine
        SwVersion   = $swInfo
        HasCP       = (Test-Path -LiteralPath (Join-Path $root 'CP_INSTALL'))
        HasAA       = (Test-Path -LiteralPath (Join-Path $root 'AA_INSTALL'))
        HasAppLog   = (Test-Path -LiteralPath (Join-Path $root 'cp-appupgrade.log'))
        HasHwLog    = (Test-Path -LiteralPath (Join-Path $root 'dh-hwinfo.log'))
    }
}

function Find-RemovableNaviDrives {
    $list = @()
    foreach ($drv in [System.IO.DriveInfo]::GetDrives()) {
        if (-not $drv.IsReady) { continue }
        if ($drv.Name -eq 'C:\') { continue }
        $dl = $drv.Name.Substring(0, 1)
        try {
            $info = Get-SdCardInfo $dl
            if ($info.HasNavi -or $info.DriveType -eq 'Removable') {
                $list += $info
            }
        } catch { }
    }
    return $list
}

function Find-CaseDiffs([string]$GoodRoot, [string]$TargetRoot) {
    $diffs = @()
    foreach ($sub in @('BIN', 'LIB')) {
        $gDir = Join-Path $GoodRoot $sub
        $tDir = Join-Path $TargetRoot $sub
        if (-not (Test-Path -LiteralPath $gDir) -or -not (Test-Path -LiteralPath $tDir)) { continue }
        $gMap = @{}
        Get-ChildItem -LiteralPath $gDir -File | ForEach-Object { $gMap[$_.Name.ToLowerInvariant()] = $_.Name }
        Get-ChildItem -LiteralPath $tDir -File | ForEach-Object {
            $k = $_.Name.ToLowerInvariant()
            if ($gMap.ContainsKey($k) -and ($gMap[$k] -cne $_.Name)) {
                $diffs += [PSCustomObject]@{
                    SubDir     = $sub
                    TargetName = $_.Name
                    GoodName   = $gMap[$k]
                    FullPath   = $_.FullName
                }
            }
        }
    }
    return $diffs
}

function Resolve-Pair {
    if ($Good -and $Target) {
        $gInfo = Get-SdCardInfo (Normalize-DriveLetter $Good)
        $tInfo = Get-SdCardInfo (Normalize-DriveLetter $Target)
        return @($gInfo, $tInfo)
    }

    $cards = @(Find-RemovableNaviDrives)
    if ($cards.Count -eq 0) {
        throw "연결된 이동식/내비게이션 SD카드를 찾지 못했습니다."
    }

    Write-Host "`n감지된 이동식/내비게이션 드라이브:" -ForegroundColor Cyan
    foreach ($c in $cards) {
        $tag = if ($c.SwVersion -and $c.Offset -gt 0 -and ($c.MbrType -in @(11, 12))) { '정상 기준 후보' }
               elseif ($c.Offset -eq 0 -or ($c.MbrType -notin @(11, 12)) -or $c.Style -ne 'MBR') { '문제 감지됨!' }
               else { '일반' }
        Write-Host ("  {0}:  [{1}] {2} {3}GB | {4} Offset={5}KB MbrType={6}({7}) Alloc={8}KB | SwVer='{9}'" -f `
            $c.DriveLetter, $tag, $c.Model, $c.TotalGB, $c.Style, $c.OffsetKB, $c.MbrType, $c.PartType, $c.AllocKB, $c.SwVersion)
    }

    $autoGood   = $cards | Where-Object { $_.SwVersion -and $_.Offset -gt 0 -and ($_.MbrType -in @(11, 12)) } | Select-Object -First 1
    $autoTarget = $cards | Where-Object { -not $autoGood -or $_.DriveLetter -ne $autoGood.DriveLetter } | Select-Object -First 1

    if (-not $Good) {
        $defG = if ($autoGood) { $autoGood.DriveLetter } else { '' }
        $inG = Read-Host "`n[정상 동작하는 기준 SD카드] 드라이브 문자 (기본: $defG)"
        $Good = if ([string]::IsNullOrWhiteSpace($inG)) { $defG } else { $inG }
    }
    if (-not $Target) {
        $defT = if ($autoTarget) { $autoTarget.DriveLetter } else { '' }
        $inT = Read-Host "[문제가 있는 점검 대상 SD카드] 드라이브 문자 (기본: $defT)"
        $Target = if ([string]::IsNullOrWhiteSpace($inT)) { $defT } else { $inT }
    }

    $gInfo = Get-SdCardInfo (Normalize-DriveLetter $Good)
    $tInfo = Get-SdCardInfo (Normalize-DriveLetter $Target)
    if ($gInfo.DriveLetter -eq $tInfo.DriveLetter) {
        throw "기준 드라이브와 대상 드라이브가 같습니다 ($($gInfo.DriveLetter):)."
    }
    return @($gInfo, $tInfo)
}

function Show-Comparison($G, $T) {
    Write-Host "`n================ [정상 $($G.DriveLetter):] vs [대상 $($T.DriveLetter):] 정밀 비교 ================" -ForegroundColor Cyan
    $rows = @(
        @{ Name='디스크 모델';       Good=$G.Model;                      Target=$T.Model }
        @{ Name='용량 / 여유';       Good="$($G.TotalGB)GB / $($G.FreeMB)MB"; Target="$($T.TotalGB)GB / $($T.FreeMB)MB" }
        @{ Name='파티션 방식';       Good=$G.Style;                      Target=$T.Style }
        @{ Name='파티션 시작 오프셋'; Good="$($G.OffsetKB) KB";          Target="$($T.OffsetKB) KB" }
        @{ Name='MBR 파티션 타입';   Good="$($G.MbrType) ($($G.PartType))"; Target="$($T.MbrType) ($($T.PartType))" }
        @{ Name='파일시스템';        Good=$G.FileSystem;                 Target=$T.FileSystem }
        @{ Name='클러스터 크기';     Good="$($G.AllocKB) KB";            Target="$($T.AllocKB) KB" }
        @{ Name='차량 swversion';    Good=$(if($G.SwVersion){$G.SwVersion}else{'(없음)'}); Target=$(if($T.SwVersion){$T.SwVersion}else{'(없음)'}) }
        @{ Name='내비 .ver 헤더';    Good=$G.VerLine;                    Target=$T.VerLine }
        @{ Name='CP/AA 패치';        Good="CP=$($G.HasCP) AA=$($G.HasAA)"; Target="CP=$($T.HasCP) AA=$($T.HasAA)" }
    )
    foreach ($r in $rows) {
        Write-Host ("  {0,-16} | 정상: {1,-26} | 대상: {2}" -f $r.Name, $r.Good, $r.Target)
    }

    Write-Host "`n[진단 결과]" -ForegroundColor Cyan
    $issues = [System.Collections.ArrayList]::new()

    if ($T.Style -ne 'MBR') {
        Write-Err "대상 $($T.DriveLetter): 의 파티션 방식이 $($T.Style) 입니다 (차량은 MBR만 인식). -> [재파티셔닝 필요]"
        $null = $issues.Add('REBUILD_PARTITION')
    }
    if ($T.Offset -eq 0) {
        Write-Err "대상 $($T.DriveLetter): 에 MBR 파티션 테이블이 없습니다 (Offset=0 KB, Superfloppy)! 차량이 /dev/mmcblk0p1 을 생성하지 못해 마운트 자체가 불가합니다. -> [MBR 재파티셔닝 + 파일 복구 필요]"
        $null = $issues.Add('REBUILD_SUPERFLOPPY')
    } elseif ($T.MbrType -notin @(11, 12)) {
        Write-Err "대상 $($T.DriveLetter): 의 MBR 파티션 타입이 $($T.MbrType) ($($T.PartType)) 입니다 (정상: 12 FAT32 XINT13). -> [MbrType 수정 필요]"
        $null = $issues.Add('FIX_MBRTYPE')
    } else {
        Write-Ok "대상 $($T.DriveLetter): MBR 파티션 구조 정상 (Offset=$($T.OffsetKB)KB, MbrType=$($T.MbrType))"
    }

    if ($T.FileSystem -ne 'FAT32') {
        Write-Err "대상 $($T.DriveLetter): 파일시스템이 $($T.FileSystem) 입니다 (차량은 FAT32 필수)."
        $null = $issues.Add('REBUILD_FS')
    } elseif ($T.AllocBytes -ne $G.AllocBytes) {
        Write-Warn "클러스터 크기 차이: 정상=$($G.AllocKB)KB vs 대상=$($T.AllocKB)KB (재포맷 시 $($G.AllocKB)KB 로 통일 권장)"
    } else {
        Write-Ok "파일시스템 및 클러스터 크기 일치 (FAT32 / $($T.AllocKB)KB)"
    }

    $caseDiffs = @(Find-CaseDiffs $G.Root $T.Root)
    if ($caseDiffs.Count -gt 0) {
        Write-Warn "BIN/LIB 파일명 대소문자 차이 $($caseDiffs.Count)건 감지:"
        foreach ($d in $caseDiffs) {
            Write-Host ("    {0}\{1}  ->  (정상 기준) {0}\{2}" -f $d.SubDir, $d.TargetName, $d.GoodName) -ForegroundColor Yellow
        }
        $null = $issues.Add('CASE_DIFF')
    } else {
        Write-Ok "BIN/LIB 파일명 대소문자 정상 기준과 일치"
    }

    if (-not $T.SwVersion -and -not $T.HasAppLog) {
        Write-Warn "대상 $($T.DriveLetter): 에 차량이 기록한 파일(swversion / cp-appupgrade.log)이 전혀 없습니다 (차량에서 마운트되지 않았음)."
    }

    return [PSCustomObject]@{
        Issues    = @($issues)
        CaseDiffs = $caseDiffs
    }
}

function Invoke-FixMbrType($G, $T) {
    if ($T.Offset -eq 0) {
        throw "대상 $($T.DriveLetter): 는 MBR 파티션 테이블이 없는 Superfloppy(Offset=0)입니다. MbrType만 변경할 수 없고 [MBR 재파티셔닝 + 복구]가 필요합니다."
    }
    $wantType = if ($G.MbrType -in @(11, 12)) { $G.MbrType } else { 12 }
    Write-Host "`n[MbrType 수정] $($T.DriveLetter): MbrType=$($T.MbrType) -> $wantType (데이터 유지)" -ForegroundColor Cyan
    $cmd = "Set-Partition -DriveLetter '$($T.DriveLetter)' -MbrType $wantType"
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    if ($isAdmin) {
        Invoke-Expression $cmd
    } else {
        Write-Warn "관리자 권한(UAC) 창이 뜨면 '예'를 눌러주세요..."
        $proc = Start-Process powershell.exe -Verb RunAs -Wait -PassThru -ArgumentList @('-NoProfile', '-Command', $cmd)
        if ($proc.ExitCode -ne 0) { throw "관리자 명령 실행 실패 (ExitCode=$($proc.ExitCode))" }
    }
    $after = Get-SdCardInfo $T.DriveLetter
    Write-Ok "수정 완료: $($after.DriveLetter): MbrType=$($after.MbrType) ($($after.PartType))"
}

function Invoke-FixCase($G, $T) {
    $diffs = @(Find-CaseDiffs $G.Root $T.Root)
    if ($diffs.Count -eq 0) {
        Write-Ok "변경할 BIN/LIB 대소문자 차이가 없습니다."
        return
    }
    Write-Host "`n[BIN/LIB 대소문자 정규화] $($diffs.Count)개 파일 이름 맞추기..." -ForegroundColor Cyan
    foreach ($d in $diffs) {
        $dir = Split-Path -Parent $d.FullPath
        $tmpName = $d.TargetName + '.__tmpcase__'
        $tmpPath = Join-Path $dir $tmpName
        Rename-Item -LiteralPath $d.FullPath -NewName $tmpName
        Rename-Item -LiteralPath $tmpPath -NewName $d.GoodName
        Write-Ok "$($d.SubDir)\$($d.TargetName) -> $($d.GoodName)"
    }
}

function Resolve-CopySource($G) {
    if ($SourceFolder) {
        if (-not (Test-Path -LiteralPath $SourceFolder -PathType Container)) {
            throw "지정한 원본 폴더가 없습니다: $SourceFolder"
        }
        return $SourceFolder
    }
    # Check likely PC NaU download folder (grandparent of sd_patch if still inside NaU)
    $parent1 = Split-Path -Parent $ScriptDir
    $parent2 = Split-Path -Parent $parent1
    $pcCand = $null
    foreach ($c in @($parent2, "$env:USERPROFILE\Downloads\NaU\GENESIS_DH_2014_DIS_Bluelink")) {
        if ($c -and (Test-Path -LiteralPath (Join-Path $c '.lge.upgrade.xml')) -and (Test-Path -LiteralPath (Join-Path $c 'HU'))) {
            $pcCand = $c; break
        }
    }

    Write-Host "`n재포맷 후 복사할 내비게이션 원본을 선택하세요:" -ForegroundColor Cyan
    if ($pcCand) {
        $pcVer = (Get-Content -LiteralPath (Join-Path $pcCand 'GENESIS_DH_2014_DIS_Bluelink.ver') -TotalCount 1 -ErrorAction SilentlyContinue)
        Write-Host "  [1] PC 최신 다운로드 폴더 (추천): $pcCand"
        Write-Host "      버전: $pcVer"
    }
    Write-Host "  [2] 정상 기준 SD카드($($G.Root))에서 그대로 복제"
    Write-Host "      버전: $($G.VerLine)"
    $ch = Read-Host "선택 (1 또는 2)"
    if ($ch -eq '1' -and $pcCand) { return $pcCand }
    if ($ch -eq '2') { return $G.Root }
    throw "원본 선택이 취소되었거나 잘못되었습니다."
}

function Invoke-Rebuild($G, $T) {
    if ($T.DriveType -ne 'Removable') {
        throw "안전 차단: $($T.DriveLetter): 는 이동식 디스크(Removable)가 아니므로 재파티셔닝할 수 없습니다 (Type=$($T.DriveType))."
    }
    if ($T.DriveLetter -eq 'C' -or $T.DriveLetter -eq 'D') {
        throw "안전 차단: $($T.DriveLetter): 드라이브는 포맷할 수 없습니다."
    }

    $src = Resolve-CopySource $G
    $alloc = if ($G.AllocBytes -in @(8192, 16384, 32768)) { $G.AllocBytes } else { 16384 }
    $unitArg = switch ($alloc) { 8192 { '8192' } 32768 { '32K' } default { '16K' } }

    Write-Host ""
    Write-Host "!!!!!!!!!!!!!!!!!!!!!!!!! 주의 !!!!!!!!!!!!!!!!!!!!!!!!!" -ForegroundColor Red
    Write-Host "  대상 디스크: Disk $($T.DiskNumber) ($($T.Model), $($T.TotalGB)GB, 드라이브 $($T.DriveLetter):)" -ForegroundColor Yellow
    Write-Host "  작업 내용:" -ForegroundColor Yellow
    Write-Host "    1) Disk $($T.DiskNumber) 초기화 -> 정식 MBR + Partition 1 (Offset 4MB) + FAT32 ($($alloc/1024)KB 클러스터)" -ForegroundColor Yellow
    Write-Host "    2) 내비게이션 파일 복사 (원본: $src, DH_CarPlay/swversion 제외)" -ForegroundColor Yellow
    if (-not $SkipPatch) {
        Write-Host "    3) CarPlay + Android Auto 패치 자동 적용 및 MD5 검증" -ForegroundColor Yellow
    }
    Write-Host "  대상 $($T.DriveLetter): 의 기존 데이터는 삭제 후 원본에서 새로 복사됩니다." -ForegroundColor Red
    Write-Host "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!" -ForegroundColor Red
    $confirm = Read-Host "계속하려면 정확히 FORMAT-$($T.DriveLetter) 를 입력하세요"
    if ($confirm -ne "FORMAT-$($T.DriveLetter)") {
        throw "사용자가 재파티셔닝을 취소했습니다."
    }

    $dpScript = Join-Path $env:TEMP ("dh_diskpart_{0}.txt" -f $PID)
    $dpContent = @(
        "select disk $($T.DiskNumber)"
        "clean"
        "convert mbr"
        "create partition primary align=4096"
        "format fs=fat32 unit=$unitArg quick"
        "assign letter=$($T.DriveLetter)"
        "exit"
    ) -join "`r`n"
    [System.IO.File]::WriteAllText($dpScript, $dpContent, [System.Text.Encoding]::ASCII)

    Write-Host "`n[1/4] 관리자 권한으로 MBR 재파티셔닝 및 FAT32($($alloc/1024)KB) 포맷 중..." -ForegroundColor Cyan
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    try {
        if ($isAdmin) {
            diskpart /s $dpScript
            if ($LASTEXITCODE -ne 0) { throw "diskpart 실패 (ExitCode=$LASTEXITCODE)" }
        } else {
            Write-Warn "관리자 권한(UAC) 창이 뜨면 '예'를 눌러주세요..."
            $proc = Start-Process diskpart.exe -Verb RunAs -Wait -PassThru -ArgumentList @('/s', "`"$dpScript`"")
            if ($proc.ExitCode -ne 0) { throw "diskpart 실패 (ExitCode=$($proc.ExitCode))" }
        }
    } finally {
        Remove-Item -LiteralPath $dpScript -Force -ErrorAction SilentlyContinue
    }

    Start-Sleep -Seconds 2
    $after = Get-SdCardInfo $T.DriveLetter
    if ($after.Style -ne 'MBR' -or $after.Offset -eq 0 -or ($after.MbrType -notin @(11, 12)) -or $after.FileSystem -ne 'FAT32') {
        throw "재파티셔닝 검증 실패: Style=$($after.Style) Offset=$($after.Offset) MbrType=$($after.MbrType) FS=$($after.FileSystem)"
    }
    Write-Ok "재파티셔닝 완료: MBR / Offset=$($after.OffsetKB)KB / MbrType=$($after.MbrType) / FAT32 $($after.AllocKB)KB"

    Write-Host "`n[2/4] 내비게이션 파일 복사 중 (약 14GB, 수 분 소요)..." -ForegroundColor Cyan
    $srcClean = $src.TrimEnd('\')
    $dstClean = $after.Root.TrimEnd('\')
    $roboArgs = @(
        $srcClean, $dstClean, '/E', '/R:2', '/W:2', '/NP', '/NDL', '/NFL',
        '/XD', 'DH_CarPlay', 'System Volume Information', 'swversion', 'CP_INSTALL', 'AA_INSTALL', '__pycache__',
        '/XF', 'AppUpgrade.stock.bak', 'cp-appupgrade.log', 'dh-hwinfo.log', 'diag-logs.txt', 'diag-logs.txt.old'
    )
    & robocopy @roboArgs
    if ($LASTEXITCODE -ge 8) {
        throw "robocopy 파일 복사 중 오류 발생 (ExitCode=$LASTEXITCODE)"
    }
    Write-Ok "내비게이션 파일 복사 완료"

    Write-Host "`n[3/4] BIN/LIB 파일명 대소문자 확인..." -ForegroundColor Cyan
    $diffs = @(Find-CaseDiffs $G.Root $after.Root)
    if ($diffs.Count -gt 0) {
        Write-Warn "정상 기준 카드($($G.DriveLetter):)와 BIN/LIB 대소문자 차이 $($diffs.Count)건 발견 (예: APPNAVI vs AppNavi)."
        $fixC = Read-Host "정상 카드와 동일하게 대소문자를 맞출까요? (Enter=예 / N=아니오)"
        if ([string]::IsNullOrWhiteSpace($fixC) -or $fixC -match '^[Yy]') {
            Invoke-FixCase $G $after
        }
    } else {
        Write-Ok "대소문자 일치"
    }

    if (-not $SkipPatch) {
        Write-Host "`n[4/4] CarPlay + Android Auto 패치 적용 및 전체 무결성 검증..." -ForegroundColor Cyan
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $PatchScript -Target $after.DriveLetter -Action apply
        if ($LASTEXITCODE -ne 0) { throw "패치 적용/검증 실패" }
    } else {
        Write-Ok "SkipPatch 지정됨: 순정 상태로 완료했습니다."
    }

    Write-Host "`n>>> 모든 복구 및 패치 작업 완료! Windows에서 '하드웨어 안전하게 제거' 후 차량에 장착하세요. <<<" -ForegroundColor Green
}

try {
    Write-Title "제네시스 DH SD카드 비교 진단 및 자동 복구 도구"
    $pair = Resolve-Pair
    $G = $pair[0]
    $T = $pair[1]
    $diag = Show-Comparison $G $T

    if ($Action -eq 'compare') {
        exit 0
    } elseif ($Action -eq 'fix-mbr') {
        Invoke-FixMbrType $G $T
    } elseif ($Action -eq 'fix-case') {
        Invoke-FixCase $G $T
    } elseif ($Action -eq 'rebuild') {
        Invoke-Rebuild $G $T
    } else {
        Write-Host "`n실행할 작업을 선택하세요:" -ForegroundColor White
        Write-Host "  [1] 대상 $($T.DriveLetter): 를 정상 MBR+FAT32($($G.AllocKB)KB)로 재구성 + 내비 복구 + CarPlay/AA 패치 (추천)"
        Write-Host "  [2] 대상 $($T.DriveLetter): MbrType 만 12(FAT32)로 변경 (Offset > 0 인 경우만 가능)"
        Write-Host "  [3] 대상 $($T.DriveLetter): BIN/LIB 파일명 대소문자만 정상 카드($($G.DriveLetter):)와 통일"
        Write-Host "  [0] 종료 (비교만 확인)"
        $ans = Read-Host "`n번호 선택"
        switch ($ans) {
            '1' { Invoke-Rebuild $G $T }
            '2' { Invoke-FixMbrType $G $T }
            '3' { Invoke-FixCase $G $T }
            '0' { Write-Host "종료합니다." }
            default { Write-Err "잘못된 입력입니다: $ans"; exit 1 }
        }
    }
} catch {
    Write-Err $_.Exception.Message
    exit 1
}
