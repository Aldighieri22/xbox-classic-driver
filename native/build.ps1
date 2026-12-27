$ErrorActionPreference = "Stop"

$root = $PSScriptRoot
$binDir = Join-Path $root "bin"
$toolchainBin = Join-Path $root "toolchain\w64devkit\bin"
$vigemDir = Join-Path $root "deps\ViGEmClient-master"
$wdiDir = Join-Path $root "deps\libwdi-1.5.1\libwdi"
$compatDir = Join-Path $root "src\wdi_compat"

if (Test-Path $toolchainBin) {
    $env:PATH = "$toolchainBin;$env:PATH"
}

New-Item -ItemType Directory -Path $binDir -Force | Out-Null

Write-Host "[*] Compilando xbox_classic_driver.exe..." -ForegroundColor Cyan
$drvRes = Join-Path $env:TEMP "driver_res.o"
& windres (Join-Path $root "src\driver.rc") -O coff -o $drvRes
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& g++ -std=c++17 -O2 -mwindows -static -static-libgcc -static-libstdc++ -DUNICODE -D_UNICODE `
    -I"$vigemDir\include" -I"$vigemDir\src" `
    (Join-Path $root "src\main.cpp") `
    (Join-Path $vigemDir "src\ViGEmClient.cpp") `
    $drvRes `
    -o (Join-Path $binDir "xbox_classic_driver.exe") `
    -lwinusb -lsetupapi -lole32 -ladvapi32 -lshell32
Remove-Item $drvRes -Force -ErrorAction SilentlyContinue
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[*] Compilando xbox_classic_tester.exe (GUI)..." -ForegroundColor Cyan
$tstRes = Join-Path $env:TEMP "tester_res.o"
& windres (Join-Path $root "src\tester.rc") -O coff -o $tstRes
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& g++ -std=c++17 -O2 -mwindows -static -static-libgcc -static-libstdc++ -DUNICODE -D_UNICODE `
    (Join-Path $root "src\tester_gui.cpp") `
    $tstRes `
    -o (Join-Path $binDir "xbox_classic_tester.exe") `
    -lgdiplus -lwinusb -lsetupapi -lole32 -ladvapi32 -lcomctl32
Remove-Item $tstRes -Force -ErrorAction SilentlyContinue
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[*] Compilando driver_setup.exe (GUI + tudo embutido)..." -ForegroundColor Cyan
$resObj = Join-Path $env:TEMP "installer_res.o"
$pkiObj = Join-Path $env:TEMP "pki.o"
$logObj = Join-Path $env:TEMP "logging.o"
& windres (Join-Path $root "src\installer.rc") -O coff -o $resObj
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& gcc -O2 -I"$compatDir" -I"$wdiDir" -c (Join-Path $wdiDir "pki.c") -o $pkiObj
& gcc -O2 -I"$compatDir" -I"$wdiDir" -c (Join-Path $wdiDir "logging.c") -o $logObj
& g++ -std=c++17 -O2 -mwindows -static -static-libgcc -static-libstdc++ `
    (Join-Path $root "src\installer.cpp") $resObj $pkiObj $logObj `
    -o (Join-Path $binDir "driver_setup.exe") `
    -lsetupapi -lnewdev -lshell32 -ladvapi32 -lcrypt32 -lwintrust -lcomctl32 -lole32 -luuid
Remove-Item $resObj, $pkiObj, $logObj -Force -ErrorAction SilentlyContinue
Remove-Item (Join-Path $binDir "instalador_driver.exe") -Force -ErrorAction SilentlyContinue
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Copy-Item (Join-Path $root "..\config.json") (Join-Path $binDir "config.json") -Force
Write-Host "[OK] Todos os binarios gerados em: $binDir" -ForegroundColor Green
