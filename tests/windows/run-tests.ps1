# RicochetFix - native Windows test run (used by GitHub Actions).
#
# Runs tests/fakegame.exe (a stand-in DirectDraw game, no Ricochet code) with
# the real winmm.dll on a real Windows machine, once per configuration:
# sets the screen to 1920x1080, moves the mouse to a known spot, takes a
# screenshot and collects RicochetFix.log + fakegame.log.
#
# Fails if a run crashes or exits early, if the log is missing, or if the
# game sees the mouse anywhere other than where the scaled picture says.
#
#   powershell -File run-tests.ps1 -Bin <folder with fakegame.exe and winmm.dll>
param([Parameter(Mandatory = $true)][string]$Bin)
$ErrorActionPreference = 'Stop'

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class Native {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
    public struct DEVMODE {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
        public short dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
        public int dmFields, dmPositionX, dmPositionY, dmDisplayOrientation, dmDisplayFixedOutput;
        public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
        public int dmICMMethod, dmICMIntent, dmMediaType, dmDitherType, dmReserved1, dmReserved2;
        public int dmPanningWidth, dmPanningHeight;
    }
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll", CharSet = CharSet.Ansi)]
    public static extern bool EnumDisplaySettings(string dev, int mode, ref DEVMODE dm);
    [DllImport("user32.dll", CharSet = CharSet.Ansi)]
    public static extern int ChangeDisplaySettings(ref DEVMODE dm, int flags);
    public static int SetResolution(int w, int h) {
        DEVMODE dm = new DEVMODE();
        dm.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
        if (!EnumDisplaySettings(null, -1, ref dm)) return -100;
        dm.dmPelsWidth = w; dm.dmPelsHeight = h;
        dm.dmFields = 0x80000 | 0x100000;   // DM_PELSWIDTH | DM_PELSHEIGHT
        return ChangeDisplaySettings(ref dm, 0);
    }
}
"@
[Native]::SetProcessDPIAware() | Out-Null

$r = [Native]::SetResolution(1920, 1080)
$screen = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
Write-Host "Screen: $($screen.Width)x$($screen.Height) (resolution change result $r)"
Get-CimInstance Win32_VideoController | ForEach-Object { Write-Host "GPU: $($_.Name)" }

# Where the 4:3 picture lands on this screen (borderless, aspect kept)
function Get-View([int]$w, [int]$h) {
    if ($w / $h -gt 800 / 600) { $vh = $h; $vw = [math]::Floor($h * 800 / 600) }
    else { $vw = $w; $vh = [math]::Floor($w * 600 / 800) }
    return @{ L = [math]::Floor(($w - $vw) / 2); T = [math]::Floor(($h - $vh) / 2); W = $vw; H = $vh }
}

$cases = @(
    @{ Name = 'gpu-fsr-fullscreen16';    Mode = 'fullscreen16'; Ini = 'Renderer=auto', 'Scaling=fsr' },
    @{ Name = 'gpu-smooth-fullscreen16'; Mode = 'fullscreen16'; Ini = 'Renderer=auto', 'Scaling=smooth' },
    @{ Name = 'gpu-sharp-fullscreen32';  Mode = 'fullscreen32'; Ini = 'Renderer=auto', 'Scaling=sharp' },
    @{ Name = 'gpu-fsr-windowed-path';   Mode = 'windowed';     Ini = 'Renderer=auto', 'Scaling=fsr' },
    @{ Name = 'gpu-fsr-supersample';     Mode = 'fullscreen16'; Ini = 'Renderer=auto', 'Scaling=fsr', 'Resolution=2560x1440' },
    @{ Name = 'gdi-fullscreen16';        Mode = 'fullscreen16'; Ini = 'Renderer=gdi', 'Scaling=smooth' }
)

$results = Join-Path (Get-Location) 'results'
New-Item -ItemType Directory -Force $results | Out-Null
$failures = @()
$view = Get-View $screen.Width $screen.Height
$mx = [int]($view.L + $view.W * 0.6667); $my = [int]($view.T + $view.H * 0.2778)
$expX = [int][math]::Floor(($mx - $view.L) * 800 / $view.W)
$expY = [int][math]::Floor(($my - $view.T) * 600 / $view.H)

foreach ($c in $cases) {
    $dir = Join-Path $results $c.Name
    New-Item -ItemType Directory -Force $dir | Out-Null
    Copy-Item (Join-Path $Bin 'fakegame.exe'), (Join-Path $Bin 'winmm.dll') $dir
    $ini = @('[Display]', 'Mode=borderless', 'Border=ambient') + $c.Ini + @('[Debug]', 'Log=1')
    Set-Content -Path (Join-Path $dir 'RicochetFix.ini') -Value $ini -Encoding Ascii

    $p = Start-Process (Join-Path $dir 'fakegame.exe') -ArgumentList "$($c.Mode) 14" -WorkingDirectory $dir -PassThru
    Start-Sleep -Seconds 6
    [Native]::SetCursorPos($mx, $my) | Out-Null
    Start-Sleep -Seconds 2
    $bmp = New-Object System.Drawing.Bitmap $screen.Width, $screen.Height
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen(0, 0, 0, 0, $bmp.Size)
    $bmp.Save((Join-Path $dir 'screen.png'), [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()

    if (-not $p.WaitForExit(40000)) { $p.Kill(); $failures += "$($c.Name): did not exit" }
    Write-Host "`n== $($c.Name) (exit $($p.ExitCode))"
    $gameLog = Join-Path $dir 'fakegame.log'
    $rfLog = Join-Path $dir 'RicochetFix.log'
    if (-not (Test-Path $gameLog)) { $failures += "$($c.Name): fakegame.log missing (crash?)"; continue }
    if (-not (Test-Path $rfLog)) { $failures += "$($c.Name): RicochetFix.log missing (DLL not loaded?)"; continue }
    $gl = Get-Content $gameLog
    Write-Host $gl
    Select-String -Path $rfLog -Pattern 'Renderer|GPU|ERROR|WARNING|Health' | ForEach-Object { Write-Host "  $($_.Line)" }
    if ($p.ExitCode -ne 0) { $failures += "$($c.Name): exit code $($p.ExitCode)" }
    if ($gl -match 'mouse=(\d+),(\d+)') {
        $gx = [int]$Matches[1]; $gy = [int]$Matches[2]
        if ([math]::Abs($gx - $expX) -gt 2 -or [math]::Abs($gy - $expY) -gt 2) {
            $failures += "$($c.Name): mouse at game $gx,$gy, expected $expX,$expY"
        } else {
            Write-Host "  mouse OK: screen $mx,$my -> game $gx,$gy"
        }
    }
}

if ($failures.Count) {
    Write-Host "`nFAILED:"
    $failures | ForEach-Object { Write-Host "  $_" }
    exit 1
}
Write-Host "`nAll Windows test runs passed."
