# Copies the vision board's SD card files to the laptop over Wi-Fi (see sd_files.c).
#
#   1. Power-cycle the box and join the "crowbox-vision" Wi-Fi, as for an update. Don't trip the
#      PIR while you're connected: the end of a visit puts the P4 to sleep, which turns Wi-Fi off.
#   2. From vision/:  .\components\wifi_ota\sd_download.ps1
#        -Filter 'img*.jpg'   only matching files (default: everything)
#        -Dest <folder>       where to put them (default: vision\training\sd_card, gitignored)
#        -DeleteAfter         delete each file from the card once it's safely copied
#   3. Training: python sort_photos.py --sd sd_card   (from vision\training)
#
# Files already in -Dest with the same size are skipped, so re-running fetches only new ones.
# To look, view or delete by hand instead, open http://192.168.4.1/files/ in a browser.
param(
    [string]$Dest = "$PSScriptRoot\..\..\training\sd_card",
    [string]$Filter = '*',
    [string]$Address = '192.168.4.1',
    [switch]$DeleteAfter
)
$ErrorActionPreference = 'Stop'

$list = curl.exe --fail --silent --show-error --max-time 60 "http://$Address/files/?list=txt"
if ($LASTEXITCODE -ne 0) {
    throw "Couldn't reach http://$Address/files/. Is the laptop on crowbox-vision, and is the window still open (power-cycle the box)?"
}
$files = @(foreach ($line in $list) {
    $name, $size, $kind = $line -split "`t"
    if ($kind -eq 'f' -and $name -like $Filter) {
        [pscustomobject]@{ Name = $name; Size = [int64]$size }
    }
})
if ($files.Count -eq 0) { Write-Host "No matching files on the card."; exit 0 }

New-Item -ItemType Directory -Force $Dest | Out-Null
$Dest = (Resolve-Path $Dest).Path
$got = 0; $skipped = 0; $failed = 0; $deleted = 0
foreach ($f in $files) {
    $out = Join-Path $Dest $f.Name
    $url = "http://$Address/files/" + [uri]::EscapeDataString($f.Name)
    $have = (Test-Path $out) -and ((Get-Item $out).Length -eq $f.Size)
    if (-not $have) {
        Write-Host ("{0} ({1:N0} KB)" -f $f.Name, ($f.Size / 1KB))
        curl.exe --fail --silent --show-error --max-time 300 -o "$out.part" $url
        if ($LASTEXITCODE -ne 0 -or (Get-Item "$out.part").Length -ne $f.Size) {
            Write-Host "  failed, skipping" -ForegroundColor Yellow
            Remove-Item "$out.part" -ErrorAction SilentlyContinue
            $failed++
            continue
        }
        Move-Item -Force "$out.part" $out
        $got++
    } else {
        $skipped++
    }
    if ($DeleteAfter) {
        curl.exe --fail --silent --show-error --max-time 30 -X DELETE $url | Out-Null
        if ($LASTEXITCODE -eq 0) { $deleted++ } else { Write-Host "  couldn't delete $($f.Name) from the card" -ForegroundColor Yellow }
    }
}
Write-Host ("Done: {0} downloaded, {1} already here, {2} failed{3}. Folder: {4}" -f $got, $skipped, $failed,
    $(if ($DeleteAfter) { ", $deleted deleted from the card" } else { "" }), $Dest) -ForegroundColor Green
