<#
.SYNOPSIS
    Instala dependências do driver user-mode para Controle de Xbox Clássico.
.DESCRIPTION
    1. Verifica/instala Python 3.12 via winget
    2. Verifica/instala ViGEmBus via winget
    3. Cria ambiente virtual (.venv) e instala pacotes Python (pyusb, libusb-package, vgamepad)
#>

$ErrorActionPreference = "Stop"

Write-Host "=== Setup Xbox Classic Driver (WinUSB + ViGEmBus) ===" -ForegroundColor Cyan

# 1. Python
$pythonCmd = Get-Command python -ErrorAction SilentlyContinue
$pythonOk = $false
if ($pythonCmd) {
    try {
        $ver = & python --version 2>&1
        if ($LASTEXITCODE -eq 0 -and $ver -match "Python 3\.") {
            Write-Host "[OK] $ver encontrado." -ForegroundColor Green
            $pythonOk = $true
        }
    } catch {}
}

if (-not $pythonOk) {
    Write-Host "[*] Instalando Python 3.12 via winget..." -ForegroundColor Yellow
    winget install --id Python.Python.3.12 -e --accept-package-agreements --accept-source-agreements
    Write-Host "[!] Se o terminal não reconhecer 'python' imediatamente, reabra o PowerShell e rode este script novamente." -ForegroundColor Yellow
    exit 0
}

# 2. ViGEmBus
$vigem = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object {
    $_.FriendlyName -like "*ViGEm*" -or $_.InstanceId -like "*VIGEM*"
}
if ($vigem) {
    Write-Host "[OK] ViGEmBus já instalado." -ForegroundColor Green
} else {
    Write-Host "[*] Instalando ViGEmBus via winget (pode pedir confirmação de Administrador)..." -ForegroundColor Yellow
    winget install --id ViGEm.ViGEmBus -e --accept-package-agreements --accept-source-agreements
}

# 3. Ambiente virtual Python
$venvPath = Join-Path $PSScriptRoot ".venv"
if (-not (Test-Path $venvPath)) {
    Write-Host "[*] Criando ambiente virtual em .venv..." -ForegroundColor Yellow
    & python -m venv $venvPath
}

$pipExe = Join-Path $venvPath "Scripts\pip.exe"
Write-Host "[*] Instalando dependências Python..." -ForegroundColor Yellow
& $pipExe install --upgrade pip
& $pipExe install -r (Join-Path $PSScriptRoot "requirements.txt")

Write-Host "`n[OK] Setup concluído!" -ForegroundColor Green
Write-Host "Próximo passo: vincule o driver WinUSB ao dispositivo USB\VID_045E&PID_0289 usando o Zadig (https://zadig.akeo.ie/)." -ForegroundColor Cyan
Write-Host "Depois, teste com: .\.venv\Scripts\python.exe .\xbox_classic_driver.py --monitor" -ForegroundColor Cyan
