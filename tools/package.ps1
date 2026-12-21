# Builds the release zips in dist\ from build\<Config> and the files in packaging\.
#   powershell -ExecutionPolicy Bypass -File tools\package.ps1
# Produces dist\Source2ToRoblox-v<version>-win64.zip and dist\Source2ToRoblox-Cloud-v<version>-win64.zip
# (the version comes from src\app\version.rc). Run build.bat first.
param([string]$Config = "Release")
$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$bin = Join-Path $root "build\$Config"
$dist = Join-Path $root "dist"
$packaging = Join-Path $root "packaging"
$ort = Join-Path $root "third_party\onnxruntime"

$rc = Get-Content (Join-Path $root "src\app\version.rc") -Raw
if ($rc -notmatch 'S2R_RC_VERSION_TEXT\s+"([0-9.]+)"') { throw "No version found in src\app\version.rc" }
$version = $Matches[1]

$editions = @(
    @{ Name = "Source2ToRoblox"; Exes = @("Source2ToRoblox.exe", "s2r-cli.exe"); Readme = "README-classic.txt" },
    @{ Name = "Source2ToRoblox-Cloud"; Exes = @("Source2ToRoblox-Cloud.exe", "s2r-cloud-cli.exe"); Readme = "README-cloud.txt" }
)

$needed = @("onnxruntime.dll", "models\clip-vit-b32-vision-int8.onnx") + ($editions | ForEach-Object { $_.Exes })
foreach ($f in $needed) {
    if (-not (Test-Path (Join-Path $bin $f))) { throw "Missing $bin\$f (run build.bat; see .gitignore for the ONNX Runtime and model downloads)" }
}

New-Item -ItemType Directory -Force $dist | Out-Null
foreach ($e in $editions) {
    $dir = Join-Path $dist $e.Name
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }   # generated folder, rebuilt below
    New-Item -ItemType Directory -Force (Join-Path $dir "models"), (Join-Path $dir "licenses") | Out-Null
    foreach ($exe in $e.Exes) { Copy-Item (Join-Path $bin $exe) $dir }
    Copy-Item (Join-Path $bin "onnxruntime.dll") $dir
    Copy-Item (Join-Path $bin "models\clip-vit-b32-vision-int8.onnx") (Join-Path $dir "models")
    Copy-Item (Join-Path $packaging $e.Readme) (Join-Path $dir "README.txt")
    Copy-Item (Join-Path $packaging "licenses\*") (Join-Path $dir "licenses")
    Copy-Item (Join-Path $ort "LICENSE") (Join-Path $dir "licenses\onnxruntime-LICENSE.txt")
    Copy-Item (Join-Path $ort "ThirdPartyNotices.txt") (Join-Path $dir "licenses\onnxruntime-ThirdPartyNotices.txt")

    $zip = Join-Path $dist ("{0}-v{1}-win64.zip" -f $e.Name, $version)
    if (Test-Path $zip) { Remove-Item -Force $zip }
    Compress-Archive -Path $dir -DestinationPath $zip
    "{0}  {1:N1} MB" -f $zip, ((Get-Item $zip).Length / 1MB)
}
