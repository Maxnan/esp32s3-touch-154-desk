$project = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\codex-mini-demo'))
$runtime = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\runtime'))
foreach ($base in @('server', 'device_api')) {
    $pidFile = Join-Path $runtime "$base.pid"
    if (-not (Test-Path $pidFile)) {
        Write-Host "[SKIP] No PID record for $base" -ForegroundColor Yellow
        continue
    }
    $savedPid = 0
    if (-not [int]::TryParse((Get-Content $pidFile -Raw).Trim(), [ref]$savedPid)) { Write-Host "[SKIP] Invalid PID file for $base"; continue }
    $proc = Get-CimInstance Win32_Process -Filter "ProcessId = $savedPid" -ErrorAction SilentlyContinue
    # Launcher starts the interpreter directly, avoiding py.exe child process leaks.
    $safe = $proc -and $proc.CommandLine -match [regex]::Escape("$base.py") -and ($proc.Name -in @('python.exe','pythonw.exe','py.exe'))
    if ($safe) {
        Stop-Process -Id $savedPid -ErrorAction SilentlyContinue
        Write-Host "[STOP] $base PID $savedPid" -ForegroundColor Green
    } else {
        Write-Host "[SKIP] PID $savedPid does not identify $base.py; no process killed." -ForegroundColor Yellow
    }
    Remove-Item $pidFile -Force
}
Write-Host 'Verify stopped listeners: Get-NetTCPConnection -LocalPort 8765,8766 -State Listen -ErrorAction SilentlyContinue'
