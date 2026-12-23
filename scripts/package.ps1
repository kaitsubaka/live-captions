# Builds live-captions and packages it with its DLLs and models for another PC:
#   dist\live-captions\
#   dist\live-captions-win64.zip          everything, works offline
#   dist\live-captions-win64-release.zip  for GitHub releases (2 GB limit): no Whisper model, start.ps1 fetches it
# -SkipBuild packages the exe already in bin\; -NoZip stops after the folder.
param([switch]$SkipBuild, [switch]$NoZip)
$ErrorActionPreference = "Stop"

$root = Split-Path $PSScriptRoot
$tools = if ($env:LIVE_CAPTIONS_TOOLS) { $env:LIVE_CAPTIONS_TOOLS } else { "$env:USERPROFILE\tools" }
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$redist = (Get-Item "$vs\VC\Redist\MSVC\14.*\x64\Microsoft.VC143.CRT" | Sort-Object { [version]$_.Parent.Parent.Name } | Select-Object -Last 1).Parent.FullName
$dist = Join-Path $root "dist"
$out = Join-Path $dist "live-captions"
$zip = Join-Path $dist "live-captions-win64.zip"
$slimZip = Join-Path $dist "live-captions-win64-release.zip"

if (-not $SkipBuild) {
    & "$root\build.cmd"
    if ($LASTEXITCODE -ne 0) { throw "build failed" }
    & "$root\build\live-captions-tests.exe"
    if ($LASTEXITCODE -ne 0) { throw "tests failed" }
}

if (Test-Path $out) { Remove-Item $out -Recurse -Force }
foreach ($z in $zip, $slimZip) { if (Test-Path $z) { Remove-Item $z -Force } }
$model = "$out\models\m2m100-418m-ct2-int8"
New-Item -ItemType Directory -Force "$out\bin\whisper", $model | Out-Null

Copy-Item "$root\package\*" $out -Recurse
Copy-Item "$root\start.ps1", "$root\overlay.html" $out
Copy-Item "$root\bin\live-captions.exe", "$tools\sdk\ctranslate2-4.9.1\bin\ctranslate2.dll" "$out\bin"
# MSVC runtime next to the exe, so the other PC does not need the VC++ redistributable.
foreach ($dll in "msvcp140.dll", "msvcp140_1.dll", "vcruntime140.dll", "vcruntime140_1.dll") {
    Copy-Item "$redist\Microsoft.VC143.CRT\$dll" "$out\bin"
}
Copy-Item "$redist\Microsoft.VC143.OpenMP\vcomp140.dll" "$out\bin"

$w = "$tools\whisper\bin"
Copy-Item "$w\whisper.dll", "$w\ggml*.dll", "$w\cudart64_12.dll", "$w\cublas64_12.dll", "$w\cublasLt64_12.dll" "$out\bin\whisper"
Copy-Item "$tools\whisper\models\ggml-large-v3-turbo.bin", "$tools\vad\ggml-silero-v6.2.0.bin" "$out\models"
$m = "$tools\translate\m2m100-418m-ct2-int8"
Copy-Item "$m\config.json", "$m\model.bin", "$m\sentencepiece.bpe.model", "$m\shared_vocabulary.json" $model

if (-not $NoZip) {
    # Windows' own bsdtar: Compress-Archive cannot write files over 2 GB.
    & "$env:SystemRoot\System32\tar.exe" -a -c -f $zip -C $dist "live-captions"
    if ($LASTEXITCODE -ne 0) { throw "zip failed" }
    & "$env:SystemRoot\System32\tar.exe" -a -c -f $slimZip --exclude "*/ggml-large-v3-turbo.bin" -C $dist "live-captions"
    if ($LASTEXITCODE -ne 0) { throw "zip failed" }
    Get-Item $zip, $slimZip | Select-Object FullName, @{ n = "GB"; e = { [math]::Round($_.Length / 1GB, 2) } }
}
