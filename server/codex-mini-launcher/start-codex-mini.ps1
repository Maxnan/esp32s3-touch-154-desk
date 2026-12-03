# Codex Mini Windows dual-service launcher (PowerShell 5.1+)
$ErrorActionPreference = 'Stop'
$project = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\codex-mini-demo'))
$runtime = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\runtime'))
$python = (Get-Command python.exe -ErrorAction Stop).Source

# Optional proxy and DEVICE_API_HOST can be set in the current shell before launch.

function Get-Listener([int]$port) {
    @(Get-NetTCPConnection -LocalPort $port -State Listen -ErrorAction SilentlyContinue)
}
function Assert-ServerFile([string]$file) {
    if (-not (Test-Path (Join-Path $project $file) -PathType Leaf)) {
        throw "Missing service source: $(Join-Path $project $file)"
    }
}
function Start-CodexService([string]$file, [int]$port, [string]$label) {
    $listener = @(Get-Listener $port)
    if ($listener.Count -gt 0) {
        $owners = ($listener | Select-Object -ExpandProperty OwningProcess -Unique) -join ', '
        Write-Host "[SKIP] Port $port already has listener (PID: $owners). $label was NOT started." -ForegroundColor Yellow
        Write-Host "       Check whether the listener is your Codex service before relying on it."
        return
    }
    $base = [IO.Path]::GetFileNameWithoutExtension($file)
    $stdout = Join-Path $runtime "$base.stdout.log"
    $stderr = Join-Path $runtime "$base.stderr.log"
    # Use unique logs on repeated starts because Start-Process cannot redirect to the same existing open log.
    $suffix = Get-Date -Format 'yyyyMMdd-HHmmss'
    $stdout = Join-Path $runtime "$base-$suffix.stdout.log"
    $stderr = Join-Path $runtime "$base-$suffix.stderr.log"
    Write-Host "[START] $label ($file; port $port)" -ForegroundColor Cyan
    $p = Start-Process -FilePath $python -ArgumentList @('-u', $file) -WorkingDirectory $project -WindowStyle Hidden -RedirectStandardOutput $stdout -RedirectStandardError $stderr -PassThru
    Set-Content -LiteralPath (Join-Path $runtime "$base.pid") -Value $p.Id -Encoding ASCII
    Start-Sleep -Seconds 2
    $listener = @(Get-Listener $port)
    if ($listener.Count -eq 0) {
        Write-Host "[ERROR] Port $port is not listening. Inspect logs:" -ForegroundColor Red
        Write-Host "        $stderr"
        if (Test-Path $stderr) { Get-Content $stderr -Tail 12 }
    } else {
        Write-Host "[OK] $label listening on port $port" -ForegroundColor Green
    }
}

try {
    Assert-ServerFile 'server.py'
    Assert-ServerFile 'device_api.py'
    New-Item -ItemType Directory -Path $runtime -Force | Out-Null
    & $python --version
    Write-Host "Project: $project"
    Write-Host "Logs:    $runtime"
    Write-Host "Device API host: $($env:DEVICE_API_HOST) (empty means 192.168.137.1)"
    Start-CodexService 'server.py' 8765 'Codex quota backend'
    Start-CodexService 'device_api.py' 8766 'ESP32 device API'
    Write-Host ''
    Write-Host 'Check listeners with: Get-NetTCPConnection -LocalPort 8765,8766 -State Listen' -ForegroundColor Gray
    Write-Host 'For WinError 10013, also inspect reserved ports: netsh interface ipv4 show excludedportrange protocol=tcp' -ForegroundColor Gray
} catch {
    Write-Host "[FATAL] $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}
