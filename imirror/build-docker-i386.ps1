# Build i386 (MeeGo 1.2 / glibc <= 2.15) imirror binary via Docker/Podman (debian/eol:wheezy).
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = Split-Path -Parent $here
$work = Join-Path $env:TEMP 'dh_imirror_build'
New-Item -ItemType Directory -Force -Path $work | Out-Null
Copy-Item -Force (Join-Path $here 'src\imirror.c') (Join-Path $work 'imirror.c')

$mbedTgz = Join-Path $work 'mbedtls-2.28.8.tar.gz'
if (!(Test-Path $mbedTgz)) {
    $cached = Join-Path $env:TEMP 'dh_aahu_docker_build\mbedtls-2.28.8.tar.gz'
    if (Test-Path $cached) {
        Copy-Item -Force $cached $mbedTgz
    } else {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        Invoke-WebRequest -Uri 'https://github.com/Mbed-TLS/mbedtls/archive/refs/tags/v2.28.8.tar.gz' -OutFile $mbedTgz -UseBasicParsing
    }
}

$buildSh = @'
set -eu
rm -rf /tmp/mbedtls-2.28.8 /tmp/obj
tar xzf /work/mbedtls-2.28.8.tar.gz -C /tmp
cd /tmp/mbedtls-2.28.8
mkdir -p /tmp/obj
for c in library/*.c; do
  gcc -std=gnu99 -O2 -march=atom -fno-pie -Iinclude -c "$c" -o "/tmp/obj/$(basename "${c%.c}").o"
done
gcc -std=gnu99 -O2 -march=atom -fno-pie -Wall -Wextra -Wno-unused-parameter -Iinclude -c /work/imirror.c -o /tmp/obj/imirror.o
gcc -fno-pie /tmp/obj/*.o -ldl -lpthread -lrt -o /work/imirror-i386
strip /work/imirror-i386
readelf -h /work/imirror-i386 | grep -E 'Class:|Machine:|Type:'
readelf -d /work/imirror-i386 | grep NEEDED
readelf -V /work/imirror-i386 | grep -E 'Name: GLIBC_' | sort -u
ls -la /work/imirror-i386
'@
[System.IO.File]::WriteAllBytes((Join-Path $work 'compile.sh'), (New-Object System.Text.UTF8Encoding($false)).GetBytes($buildSh.Replace("`r`n","`n")))
docker run --rm --platform linux/386 -v "${work}:/work" debian/eol:wheezy /bin/bash /work/compile.sh
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }
Copy-Item -Force (Join-Path $work 'imirror-i386') (Join-Path $root 'sd_patch\payload\IM_INSTALL\imirror')
Write-Host "BUILD SUCCESS: sd_patch\payload\IM_INSTALL\imirror" -ForegroundColor Green
