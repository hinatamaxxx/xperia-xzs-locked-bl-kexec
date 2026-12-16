[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ArtifactsDir,
    [string]$AdbPath = "adb",
    [int]$SettleSec = 30,
    [int]$WaitBootSec = 180,
    [switch]$BlankFbBeforeExec,
    [switch]$StayInLineage11
)

$ErrorActionPreference = 'Stop'
$adb = $AdbPath
$repoDir = $ArtifactsDir
$remoteDir = '/data/local/tmp/kexec_rom_boot'
$markerScript = Join-Path $repoDir 'work\kexec-bisect\phase-d\runner\Invoke-DMarkerStep-windows.ps1'

$env:XZS_KEXEC_DEVICE_SERIAL = (& $adb get-serialno).Trim()
if (-not $env:XZS_KEXEC_DEVICE_SERIAL) { throw 'No ADB device connected.' }

$files = @(
    @{ Name = 'root';      Local = (Join-Path $repoDir 'work\temp-root-xzs\cve2019-2215-3.18\su98-memory-kallsyms'); Remote = "$remoteDir/root"; Mode = '700' },
    @{ Name = 'core';      Local = (Join-Path $repoDir 'work\kexec-mod-arm64\kernel\kexec_mod.ko');                    Remote = "$remoteDir/kexec_mod.ko"; Mode = '600' },
    @{ Name = 'arm64';     Local = (Join-Path $repoDir 'work\kexec-bisect\phase-d\d-route-variant\tree\arch\arm64\kexec_mod_arm64.ko'); Remote = "$remoteDir/kexec_mod_arm64.ko"; Mode = '600' },
    @{ Name = 'kexec';     Local = (Join-Path $repoDir 'work\kexec-tools-2.0.32-msys\build\sbin\kexec');              Remote = "$remoteDir/kexec"; Mode = '700' },
    @{ Name = 'kernel';    Local = (Join-Path $repoDir 'work\kexec-payload\custom-marker-pmsg\Image');                Remote = "$remoteDir/kernel.Image"; Mode = '600' },
    @{ Name = 'dtb';       Local = (Join-Path $repoDir 'work\kexec-payload\custom-marker-pmsg\keyaki-sbm-memfix.dtb'); Remote = "$remoteDir/matching.dtb"; Mode = '600' },
    @{ Name = 'initramfs'; Local = (Join-Path $repoDir 'work\custom-rom\ramdisk-lineage18.1-sd-ext4.cpio.gz');        Remote = "$remoteDir/ramdisk.cpio.gz"; Mode = '600' }
)

foreach ($f in $files) {
    if (-not (Test-Path -LiteralPath $f.Local)) { throw "Missing artifact: $($f.Local)" }
    $h = (Get-FileHash -Algorithm SHA256 -LiteralPath $f.Local).Hash.Substring(0, 8)
    $sz = (Get-Item -LiteralPath $f.Local).Length
    Write-Output "ARTIFACT $($f.Name): bytes=$sz sha256=${h}..."
}

$se = (& $adb shell getenforce).Trim()
$bc = (& $adb shell getprop sys.boot_completed).Trim()
$rel = (& $adb shell getprop ro.build.version.release).Trim()
Write-Output "PRE_STATE: android=$rel boot_completed=$bc selinux=$se"
if ($bc -ne '1') { throw "Device not boot_completed=1" }

if ($SettleSec -gt 0) {
    Write-Output "Settling ${SettleSec}s before kexec..."
    Start-Sleep $SettleSec
}

Write-Output "Staging artifacts to $remoteDir..."
& $adb shell "rm -rf $remoteDir && mkdir -p $remoteDir"
foreach ($f in $files) {
    & $adb push $f.Local $f.Remote | Out-Null
    & $adb shell "chmod $($f.Mode) $($f.Remote)"
}

$bootSh = @'
set -e
sync
insmod __RDIR__/kexec_mod_arm64.ko
insmod __RDIR__/kexec_mod.ko
i=0
while [ "$i" -lt 10 ] && [ ! -c /dev/kexec ]; do
    sleep 1
    i=$((i+1))
done
test -c /dev/kexec
BASE_CMDLINE="$(cat /proc/cmdline)"
echo "STEP=KEXEC_LOAD_BEGIN"
__RDIR__/kexec -l -c __RDIR__/kernel.Image --initrd=__RDIR__/ramdisk.cpio.gz --dtb=__RDIR__/matching.dtb --no-checks --command-line="$BASE_CMDLINE enforcing=0 androidboot.selinux=permissive maxcpus=1 panic=5 slab_nomerge clk_ignore_unused"
test "$(cat /sys/kernel/kexec_loaded)" = "1"
echo "STEP=KEXEC_LOAD_OK"
for c in 1 2 3; do
    if [ -w /sys/devices/system/cpu/cpu$c/online ]; then
        echo 0 > /sys/devices/system/cpu/cpu$c/online 2>/dev/null || true
    fi
done
echo "ONLINE=$(cat /sys/devices/system/cpu/online)"
sync
SDHC_POWER=/sys/devices/soc/74a4900.sdhci/power
if [ ! -b /dev/block/mmcblk1 ]; then
    echo "FATAL: stock external SD block device /dev/block/mmcblk1 is missing"
    exit 1
fi
if [ -w "$SDHC_POWER/control" ]; then
    echo on > "$SDHC_POWER/control"
fi
dd if=/dev/block/mmcblk1 of=/dev/null bs=4096 count=1
echo "SD_PRIME_OK runtime=$(cat "$SDHC_POWER/runtime_status" 2>/dev/null || true)"
__BLANK_FB__
sync
sleep 2
echo "STEP=KEXEC_EXEC_BEGIN"
__RDIR__/kexec -e --no-ifdown
'@.Replace('__RDIR__', $remoteDir).Replace('__BLANK_FB__', $(if ($BlankFbBeforeExec) { 'echo 1 > /sys/class/graphics/fb0/blank 2>/dev/null || true; sleep 1; echo "FB_BLANK_OK=$(cat /sys/class/graphics/fb0/blank 2>/dev/null || true)"' } else { '' }))

$b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($bootSh))
& $adb shell "echo $b64 | base64 -d > $remoteDir/go.sh && chmod 700 $remoteDir/go.sh"

# Ensure display/MDSS stays awake right before kexec (avoid lockscreen timeout during settle+staging)
& $adb shell "svc power stayon usb; input keyevent KEYCODE_WAKEUP" | Out-Null

Write-Output "=== Executing kexec into LineageOS 18.1 (SD ext4 loopback) ==="
$ErrorActionPreference = 'Continue'
& $adb shell "$remoteDir/root < $remoteDir/go.sh"
Write-Output "KEXEC_SHELL_EXIT=$LASTEXITCODE"
$ErrorActionPreference = 'Stop'

Write-Output "Waiting for ADB to return (up to ${WaitBootSec}s)..."
Start-Sleep 8
$deadline = (Get-Date).AddSeconds($WaitBootSec)
$connected = $false
while ((Get-Date) -lt $deadline) {
    $ErrorActionPreference = 'SilentlyContinue'
    $st = (& $adb get-state 2>$null)
    if ($st -and $st.Trim() -eq 'device') {
        $connected = $true
        break
    }
    Start-Sleep 3
}
$ErrorActionPreference = 'Stop'

if (-not $connected) {
    Write-Output "ADB_NOT_BACK_WITHIN_${WaitBootSec}s"
    exit 2
}

Write-Output "=== ADB CONNECTED; polling release until ${WaitBootSec}s (no early stock verdict) ==="
# Trial #132 observation fix (desk-designed, see record): the old single probe
# took a stock adbd that appears DURING a reboot as the final verdict. Now every
# 2 s we record ro.build.version.release, sys.boot_completed and uptime. Any Android 11
# state is captured in full (ps, lshal, dmesg, logcat) and re-captured each 60 s.
# E12 is read only after the device is back on stock.
$bootStart = Get-Date
$obsDir = Join-Path $repoDir ("work\kexec-bisect\phase-d\runner\logs\obs-" + (Get-Date -Format yyyyMMdd-HHmmss))
New-Item -ItemType Directory -Force -Path $obsDir | Out-Null
$ErrorActionPreference = 'SilentlyContinue'
$series = New-Object System.Collections.ArrayList
$seen11 = $false
$captured11 = $false
$sfTested = $false
$stockCount = 0
$next60 = $bootStart
$pollDeadline = $bootStart.AddSeconds($WaitBootSec)
while ((Get-Date) -lt $pollDeadline) {
    $t = [int]((Get-Date) - $bootStart).TotalSeconds
    $rel = (& $adb shell getprop ro.build.version.release 2>$null | Out-String).Trim()
    $bc = (& $adb shell getprop sys.boot_completed 2>$null | Out-String).Trim()
    [void]$series.Add("t=$t rel=$rel boot_completed=$bc")
    if ($rel -eq '8.0.0' -and $bc -eq '1') {
        $stockCount++
        if ($stockCount -ge 5) {
            Write-Output "STOCK_RETURNED_AT_T=$t seen11=$seen11"
            break
        }
    } else {
        $stockCount = 0
    }
    if ($rel -eq '11') {
        if (-not $seen11) {
            $seen11 = $true
            Write-Output "LINEAGE11_SEEN_AT_T=$t"
        }
        if (-not $captured11) {
            $dm = (& $adb shell 'dmesg' 2>$null | Out-String)
            if ($dm.Length -gt 500) {
                $captured11 = $true
                Write-Output "LINEAGE11_CAPTURED_AT_T=$t dmesg_len=$($dm.Length)"
                $dm | Set-Content (Join-Path $obsDir "dmesg-first11.txt")
                (& $adb shell 'echo kexec_kernel=$(uname -r); getprop | grep -E "ro.board.platform|ro.hardware|ro.kexec|init.svc.surfaceflinger|init.svc.zygote|init.svc.hwcomposer|sys.usb.ffs.ready"' 2>$null | Out-String) | Set-Content (Join-Path $obsDir "state-first11.txt")
                (& $adb shell 'ps -A' 2>$null | Out-String) | Set-Content (Join-Path $obsDir "ps-first11.txt")
                (& $adb shell 'lshal' 2>$null | Out-String) | Set-Content (Join-Path $obsDir "lshal-first11.txt")
                (& $adb shell 'ls -la /dev/kgsl* /dev/graphics/* /sys/class/kgsl/kgsl-3d0/ /vendor/firmware/a530* /firmware/image/a530* 2>&1' 2>$null | Out-String) | Set-Content (Join-Path $obsDir "gpu-first11.txt")
            }
        } elseif (-not $sfTested -and $t -ge 45) {
            $sfTested = $true
            Write-Output "SURFACEFLINGER_LIVE_TEST_AT_T=$t"
            (& $adb shell 'echo "init.svc.surfaceflinger=$(getprop init.svc.surfaceflinger)"; echo "init.svc.bootanim=$(getprop init.svc.bootanim)"; echo "sys.boot_completed=$(getprop sys.boot_completed)"; echo "=== WIFI_PCIE ==="; ls -la /sys/bus/pci/devices 2>&1; ip link 2>&1 | head -n 20; dmesg | grep -iE "pcie|bcmdhd|dhd|wlan" | tail -n 25; echo "=== DUMPSYS_SF_GLES ==="; timeout 8 dumpsys SurfaceFlinger 2>&1 | grep -iE "GLES:|EGL|Display 0|60fps|ColorMode" | head -n 25' 2>$null | Out-String) | Set-Content (Join-Path $obsDir "sf-test.txt")
            & $adb shell 'timeout 8 screencap -p /data/local/tmp/sf-cap.png 2>/dev/null' | Out-Null
            & $adb pull /data/local/tmp/sf-cap.png (Join-Path $obsDir "screen-t$t.png") 2>$null | Out-Null
            (& $adb shell 'dmesg | tail -n 120' 2>$null | Out-String) | Set-Content (Join-Path $obsDir "dmesg-after-sf.txt")
            (& $adb shell 'logcat -d -b main -b system -b crash | grep -iE "SurfaceFlinger|RenderEngine|Adreno|kgsl|libEGL|swiftshader|HWC|hwcomposer|gralloc|mapper|AudioFlinger|audio.primary|bluetooth|bt_hci|Zygote64|SystemServer|ActivityManager|BootAnimation|FATAL|SIGABRT|SIGSEGV" | tail -n 200' 2>$null | Out-String) | Set-Content (Join-Path $obsDir "logcat-after-sf.txt")
            Write-Output "SURFACEFLINGER_LIVE_TEST_DONE"
        }
        if (((Get-Date) - $next60).TotalSeconds -ge 0) {
            (& $adb shell 'logcat -d -b main -b system -b crash' 2>$null | Out-String) | Set-Content (Join-Path $obsDir "logcat-t$t.txt")
            $next60 = (Get-Date).AddSeconds(60)
        }
        if ($bc -eq '1') {
            Write-Output "LINEAGE11_BOOT_COMPLETED_AT_T=$t"
            if ($StayInLineage11) {
                $series | Set-Content (Join-Path $obsDir 'rel-series.txt')
                Write-Output "OBS_DIR=$obsDir seen11=$seen11 samples=$($series.Count)"
                Write-Output "STAY_IN_LINEAGE11_OK"
                exit 0
            }
            break
        }
    }
    Start-Sleep 2
}
$series | Set-Content (Join-Path $obsDir 'rel-series.txt')
$ErrorActionPreference = 'Stop'
Write-Output "OBS_DIR=$obsDir seen11=$seen11 samples=$($series.Count)"
if ($StayInLineage11 -and $seen11) {
    Write-Output "STAY_IN_LINEAGE11_OK"
    exit 0
}

Write-Output "=== WAIT FOR STOCK, THEN READING E12 PMSG DIAGNOSTIC ==="
$ErrorActionPreference = 'SilentlyContinue'
& $adb shell "rm -rf $remoteDir" | Out-Null
for ($i = 0; $i -lt 60; $i++) {
    $disp = (& $adb shell getprop ro.build.display.id 2>$null | Out-String).Trim()
    if ($disp -match '41\.3\.D\.1\.199') { break }
    Start-Sleep 2
}
$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrEmpty($env:XZS_KEXEC_DEVICE_SERIAL)) {
    $env:XZS_KEXEC_DEVICE_SERIAL = (& $adb get-serialno 2>$null | Out-String).Trim()
}
& powershell -NoProfile -ExecutionPolicy Bypass -File $markerScript -Mode Read -Label E12
