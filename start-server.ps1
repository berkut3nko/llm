# Superseded by the harness: `llm start [balanced|long|safe]` (see README.md). Kept as a shortcut.
param([string]$Profile = "balanced")
& python -I "$PSScriptRoot\harness\llm.py" start $Profile
