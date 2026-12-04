# Append system telemetry every N seconds to logs\telemetry.csv (flushed each line, survives hard freezes).
# Usage: powershell -NoProfile -File tools\telemetry.ps1 [-Interval 5]
param([int]$Interval = 5)
$out = Join-Path (Split-Path $PSScriptRoot -Parent) "logs\telemetry.csv"
$counters = @(
    '\Memory\Available MBytes',
    '\Memory\Committed Bytes',
    '\Memory\Pages/sec',
    '\Processor Information(_Total)\% Processor Utility',
    '\Processor Information(_Total)\% of Maximum Frequency',
    '\GPU Adapter Memory(*)\Shared Usage',
    '\GPU Engine(*engtype_Compute*)\Utilization Percentage',
    '\GPU Engine(*engtype_3D*)\Utilization Percentage'
)
if (-not (Test-Path $out)) {
    "time,avail_gb,committed_gb,pages_s,cpu_util,cpu_freq_pct,gpu_shared_gb,gpu_compute_pct,gpu_3d_pct,llama_private_gb" |
        Out-File -Encoding ascii $out
}
while ($true) {
    try {
        $s = (Get-Counter $counters -ErrorAction SilentlyContinue).CounterSamples
        $get = { param($pat) ($s | Where-Object Path -like $pat | Measure-Object CookedValue -Sum).Sum }
        $llama = (Get-Process llama-*, llm -ErrorAction SilentlyContinue | Measure-Object PrivateMemorySize64 -Sum).Sum
        $line = [string]::Format([Globalization.CultureInfo]::InvariantCulture,
            "{0},{1:F1},{2:F1},{3:F0},{4:F0},{5:F0},{6:F2},{7:F0},{8:F0},{9:F2}", (Get-Date -Format "HH:mm:ss"),
            ((& $get '*available mbytes') / 1KB), ((& $get '*committed bytes') / 1GB), (& $get '*pages/sec'),
            (& $get '*% processor utility'), (& $get '*% of maximum frequency'), ((& $get '*shared usage') / 1GB),
            (& $get '*engtype_compute*'), (& $get '*engtype_3d*'), ($llama / 1GB))
        [System.IO.File]::AppendAllText($out, $line + "`r`n")
    } catch {}
    Start-Sleep $Interval
}
