<#
.SYNOPSIS
  Installs the DLSS-G for RDR2 addon and NVIDIA's Streamline runtime files into the game folder.

.DESCRIPTION
  1. Copies dlssg-rdr2.addon64 (from this folder) next to RDR2.exe.
  2. Puts the Streamline DLLs DLSS Frame Generation needs into <game>\dlssg-rdr2\.
     They come from the official Streamline SDK release on GitHub (NVIDIA-RTX/Streamline),
     either downloaded by this script or taken from a zip you downloaded yourself (-StreamlineZip).

  ReShade itself (6.8.0 or newer, the build "with full add-on support", installed for Vulkan) is not
  installed by this script.

.EXAMPLE
  .\install.ps1 -GameDir "D:\SteamLibrary\steamapps\common\Red Dead Redemption 2"

.EXAMPLE
  .\install.ps1 -GameDir "C:\Games\RDR2" -StreamlineZip "$HOME\Downloads\streamline-sdk-v2.14.16.zip"
#>
param(
    [Parameter(Mandatory = $true)][string]$GameDir,
    [string]$StreamlineZip = "",
    [string]$StreamlineVersion = "v2.14.16"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path (Join-Path $GameDir "RDR2.exe"))) {
    throw "RDR2.exe not found in '$GameDir'."
}

# 1. The addon
$addon = Join-Path $PSScriptRoot "dlssg-rdr2.addon64"
if (Test-Path $addon) {
    Copy-Item $addon $GameDir -Force
    Write-Host "Copied dlssg-rdr2.addon64 to $GameDir"
} else {
    Write-Warning "dlssg-rdr2.addon64 is not next to this script; copy it into the game folder yourself."
}

# 2. Streamline runtime
$needed = @("sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "nvngx_dlssg.dll")
$target = Join-Path $GameDir "dlssg-rdr2"
New-Item -ItemType Directory -Force $target | Out-Null

$temp = Join-Path ([System.IO.Path]::GetTempPath()) ("dlssg-rdr2-" + [guid]::NewGuid())
New-Item -ItemType Directory -Force $temp | Out-Null
try {
    if ($StreamlineZip -eq "") {
        Write-Host "Looking up Streamline $StreamlineVersion on GitHub..."
        $release = Invoke-RestMethod "https://api.github.com/repos/NVIDIA-RTX/Streamline/releases/tags/$StreamlineVersion" -Headers @{ "User-Agent" = "dlssg-rdr2" }
        $asset = $release.assets | Where-Object { $_.name -like "*.zip" -and $_.name -notlike "*source*" } | Select-Object -First 1
        if ($null -eq $asset) { throw "No zip asset found in Streamline release $StreamlineVersion. Download it manually and pass -StreamlineZip." }
        $StreamlineZip = Join-Path $temp $asset.name
        Write-Host "Downloading $($asset.name) ($([math]::Round($asset.size / 1MB)) MB)..."
        Invoke-WebRequest $asset.browser_download_url -OutFile $StreamlineZip -Headers @{ "User-Agent" = "dlssg-rdr2" }
    }

    Expand-Archive $StreamlineZip -DestinationPath (Join-Path $temp "sdk") -Force
    foreach ($name in $needed) {
        # Production binaries live in bin\x64; skip the development/debug copies
        $file = Get-ChildItem -Path (Join-Path $temp "sdk") -Recurse -Filter $name |
            Where-Object { $_.FullName -notmatch "\\(development|debug)\\" -and $_.FullName -match "\\x64\\" } |
            Select-Object -First 1
        if ($null -eq $file) { throw "$name not found in the Streamline SDK zip." }
        Copy-Item $file.FullName $target -Force
        Write-Host "  $name <- $($file.FullName.Substring($temp.Length + 1))"
    }
    Write-Host "Streamline files installed to $target"
} finally {
    Remove-Item $temp -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host ""
Write-Host "Done. In RDR2: API = Vulkan, upscaling = DLSS. Open the ReShade menu (Home) > Add-ons > DLSS-G for RDR2."
