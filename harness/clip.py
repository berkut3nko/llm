"""Read an image from the Windows clipboard (Win+Shift+S snip) as base64 PNG, downscaled for faster vision prefill."""
import base64
import os
import subprocess
import sys
import tempfile

MAX_SIDE = 1280  # bigger images cost many more vision tokens at ~90 t/s prompt speed

PS = r"""
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
$img = [System.Windows.Forms.Clipboard]::GetImage()
if ($img -eq $null) { exit 3 }
$max = {max}
$scale = [Math]::Min(1.0, $max / [Math]::Max($img.Width, $img.Height))
$w = [int]($img.Width * $scale); $h = [int]($img.Height * $scale)
$bmp = New-Object System.Drawing.Bitmap $w, $h
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$g.DrawImage($img, 0, 0, $w, $h)
$bmp.Save('{out}', [System.Drawing.Imaging.ImageFormat]::Png)
"$($img.Width)x$($img.Height) -> ${w}x${h}"
"""


def clipboard_png_b64():
    out = os.path.join(tempfile.gettempdir(), "llm-clip.png")
    r = subprocess.run(["powershell", "-NoProfile", "-STA", "-Command",
                        PS.replace("{max}", str(MAX_SIDE)).replace("{out}", out)],
                       capture_output=True, text=True)
    if r.returncode == 3:
        sys.exit("no image in clipboard - snip with Win+Shift+S first")
    if r.returncode != 0:
        sys.exit(f"clipboard read failed: {r.stderr.strip()[:300]}")
    print(f"[clipboard image {r.stdout.strip()}]", file=sys.stderr)
    with open(out, "rb") as f:
        return base64.b64encode(f.read()).decode()
