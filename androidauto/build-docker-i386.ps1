# Build i386 (MeeGo 1.2 / glibc <= 2.15) aahu binary with CH_NAV (-N HUD) via Docker Desktop.
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = Split-Path -Parent $here
$payloadAahu = Join-Path $root 'sd_patch\payload\AA_INSTALL\aahu'

Write-Host '[1/4] Checking Docker daemon...' -ForegroundColor Cyan
docker info --format 'Docker {{.ServerVersion}}'

$work = Join-Path $env:TEMP 'dh_aahu_docker_build'
New-Item -ItemType Directory -Force -Path $work | Out-Null
Copy-Item -Force (Join-Path $here 'src\aahu.c') (Join-Path $work 'aahu.c')

Write-Host '[2/4] Extracting AA head-unit PEM cert/key from existing aahu binary...' -ForegroundColor Cyan
@'
import re, sys
b = open(sys.argv[1], 'rb').read()
cert = re.search(rb'-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----\n?', b, re.S).group(0).decode('ascii')
key  = re.search(rb'-----BEGIN RSA PRIVATE KEY-----.*?-----END RSA PRIVATE KEY-----\n?', b, re.S).group(0).decode('ascii')
def cstr(name, s):
    lines = ['    "%s\\n"' % ln for ln in s.splitlines()]
    return 'static const char %s[] =\n' % name + '\n'.join(lines) + ';\n'
open(sys.argv[2], 'w', encoding='ascii', newline='\n').write(cstr('aa_cert', cert) + '\n' + cstr('aa_key', key))
print('Extracted aa_cert (%dB) + aa_key (%dB)' % (len(cert), len(key)))
'@ | python - $payloadAahu (Join-Path $work 'aa_cert.h')

$mbedTgz = Join-Path $work 'mbedtls-2.28.8.tar.gz'
if (!(Test-Path $mbedTgz)) {
    Write-Host '[3/4] Downloading mbedTLS v2.28.8 on host (TLS 1.2+)...' -ForegroundColor Cyan
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    Invoke-WebRequest -Uri 'https://github.com/Mbed-TLS/mbedtls/archive/refs/tags/v2.28.8.tar.gz' -OutFile $mbedTgz -UseBasicParsing
} else {
    Write-Host '[3/4] Using cached mbedTLS v2.28.8 tarball' -ForegroundColor Cyan
}

Write-Host '[4/4] Compiling i386 glibc-2.13 aahu inside Docker (debian/eol:wheezy)...' -ForegroundColor Cyan
$buildSh = @'
set -eu
apt-get -o Acquire::Check-Valid-Until=false update -qq
apt-get -o Acquire::Check-Valid-Until=false install -y -qq --force-yes gcc libc6-dev binutils python >/dev/null
rm -rf /tmp/mbedtls-2.28.8 /tmp/obj
tar xzf /work/mbedtls-2.28.8.tar.gz -C /tmp
cd /tmp/mbedtls-2.28.8
python -c '
p = "library/x509.c"
s = open(p).read()
needle = "    /*\n     * We should have parsed all characters at this point"
patch  = "    if (5 == len && (\x27+\x27 == **p || \x27-\x27 == **p)) { /* aahu: utc offset */\n        (*p) += 5;\n        len -= 5;\n    }\n\n"
assert needle in s
open(p, "w").write(s.replace(needle, patch + needle, 1))
'
mkdir -p /tmp/obj
for c in library/*.c; do
  gcc -std=gnu99 -O2 -march=atom -fno-pie -Iinclude -c "$c" -o "/tmp/obj/$(basename "${c%.c}").o"
done
gcc -std=gnu99 -O2 -march=atom -fno-pie -Wall -Wextra -Wno-unused-parameter -I/work -Iinclude -c /work/aahu.c -o /tmp/obj/aahu.o
gcc -fno-pie /tmp/obj/*.o -ldl -lpthread -o /work/aahu-i386
strip /work/aahu-i386
echo "=== ELF / GLIBC VERIFICATION ==="
readelf -h /work/aahu-i386 | grep -E 'Class:|Machine:|Type:'
readelf -d /work/aahu-i386 | grep NEEDED
readelf -V /work/aahu-i386 | grep -E 'Name: GLIBC_' | sort -u
ls -la /work/aahu-i386
'@
[System.IO.File]::WriteAllBytes((Join-Path $work 'compile.sh'), (New-Object System.Text.UTF8Encoding($false)).GetBytes($buildSh.Replace("`r`n","`n")))

docker run --rm --platform linux/386 -v "${work}:/work" debian/eol:wheezy /bin/bash /work/compile.sh
if ($LASTEXITCODE -ne 0) { throw "Docker build failed with exit code $LASTEXITCODE" }
Write-Host "BUILD SUCCESS: $work\aahu-i386" -ForegroundColor Green
