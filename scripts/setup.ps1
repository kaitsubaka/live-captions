# Builds live-captions from source (see setup.cmd). Everything it downloads goes to
# %LIVE_CAPTIONS_TOOLS% (default %USERPROFILE%\tools). -Yes installs missing build tools without asking.
param([switch]$Yes)
$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

$root = Split-Path $PSScriptRoot
if (-not $env:LIVE_CAPTIONS_TOOLS) { $env:LIVE_CAPTIONS_TOOLS = "$env:USERPROFILE\tools" }
$tools = $env:LIVE_CAPTIONS_TOOLS
$sdk = "$tools\sdk"

function Step($text) { Write-Host "`n== $text" -ForegroundColor Magenta }

function Test-Msvc {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { return $false }
    return [bool](& $vswhere -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
}

function Update-Path {
    $env:PATH = $env:PATH + ";" + [Environment]::GetEnvironmentVariable("PATH", "Machine") + ";" + [Environment]::GetEnvironmentVariable("PATH", "User")
}

# curl resumes a partial download; the hash decides whether the file is good.
function Get-Verified($url, $path, $sha256) {
    if ((Test-Path $path) -and (Get-FileHash $path).Hash -eq $sha256) { Write-Host "ok: $path"; return }
    New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
    Write-Host "downloading $url"
    & curl.exe -L --fail --retry 5 -C - -o "$path.part" $url
    if ($LASTEXITCODE -ne 0) { throw "download failed: $url (run setup.cmd again to resume)" }
    if ((Get-FileHash "$path.part").Hash -ne $sha256) {
        Remove-Item "$path.part"
        throw "wrong checksum, deleted: $url"
    }
    Move-Item "$path.part" $path -Force
}

Step "Build tools"
$needed = @(
    @{ ok = { Test-Msvc }; id = "Microsoft.VisualStudio.2022.BuildTools"; extra = @("--override", "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended") }
    @{ ok = { Get-Command cmake -ErrorAction SilentlyContinue }; id = "Kitware.CMake"; extra = @() }
    @{ ok = { Get-Command ninja -ErrorAction SilentlyContinue }; id = "Ninja-build.Ninja"; extra = @() }
    @{ ok = { Get-Command git -ErrorAction SilentlyContinue }; id = "Git.Git"; extra = @() }
    @{ ok = { Get-Command uv -ErrorAction SilentlyContinue }; id = "astral-sh.uv"; extra = @() }
)
foreach ($t in $needed) {
    if (& $t.ok) { Write-Host "ok: $($t.id)"; continue }
    if (-not $Yes -and (Read-Host "$($t.id) is missing. Install it with winget? (y/n)") -notmatch '^[ySs]') { throw "$($t.id) is needed to build" }
    $extra = $t.extra
    & winget install --id $t.id -e --accept-source-agreements --accept-package-agreements @extra
    Update-Path
    if (-not (& $t.ok)) { throw "$($t.id) was not found after installing it; restart Windows and run setup.cmd again" }
}

Step "whisper.cpp 1.9.6 (CUDA 12.4 build)"
$wbin = "$tools\whisper\bin"
if (-not (Test-Path "$wbin\ggml-cuda.dll")) {
    $zip = "$tools\whisper\whisper-cuda.zip"
    Get-Verified "https://github.com/ggml-org/whisper.cpp/releases/download/b5907/whisper-bin-win-cuda-12.4.0-x64.zip" $zip "34f872ce724ca1ff0a4afca481853e5ee74250f8cb22153e499f953562846039"
    $tmp = "$tools\whisper\unzip"
    if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
    New-Item -ItemType Directory -Force $tmp, $wbin | Out-Null
    & "$env:SystemRoot\System32\tar.exe" -x -f $zip -C $tmp
    if ($LASTEXITCODE -ne 0) { throw "cannot extract $zip" }
    $from = (Get-ChildItem $tmp -Recurse -Filter ggml-cuda.dll | Select-Object -First 1).DirectoryName
    Get-ChildItem "$from\*.dll" | Where-Object Name -ne "ggml-cuda.dll" | Move-Item -Destination $wbin -Force
    Move-Item "$from\ggml-cuda.dll" $wbin  # last: it marks this step as complete
    Remove-Item $tmp, $zip -Recurse -Force
}

Step "Models"
Get-Verified "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-large-v3-turbo.bin" "$tools\whisper\models\ggml-large-v3-turbo.bin" "1fc70f774d38eb169993ac391eea357ef47c88757ef72ee5943879b7e8e2bc69"
Get-Verified "https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v6.2.0.bin" "$tools\vad\ggml-silero-v6.2.0.bin" "2aa269b785eeb53a82983a20501ddf7c1d9c48e33ab63a41391ac6c9f7fb6987"
$m2m = "$tools\translate\m2m100-418m-ct2-int8"
if (-not (Test-Path "$m2m\model.bin")) {
    # Converts Meta's original model with CTranslate2's own tool, in a throwaway uv environment.
    $env:HF_HOME = "$tools\translate\hf-cache"
    & uvx --python 3.12 --from "ctranslate2==4.9.1" --with "transformers<5" --with torch --with sentencepiece ct2-transformers-converter `
        --model facebook/m2m100_418M --revision 55c2e61bbf05dfb8d7abccdc3fae6fc8512fd636 `
        --quantization int8 --copy_files sentencepiece.bpe.model --output_dir $m2m --force
    if ($LASTEXITCODE -ne 0) { throw "M2M100 conversion failed" }
    Remove-Item $env:HF_HOME -Recurse -Force
}

Step "Libraries (CTranslate2, oneDNN, sentencepiece): the long part"
if (-not (Test-Path "$sdk\ctranslate2-4.9.1\bin\ctranslate2.dll") -or -not (Test-Path "$sdk\sentencepiece-0.2.3\lib\libprotobuf-lite.lib") -or -not (Test-Path "$sdk\whisper.cpp-1.9.6\lib\whisper.lib")) {
    & "$PSScriptRoot\build-deps.cmd"
    if ($LASTEXITCODE -ne 0) { throw "building the libraries failed" }
    Remove-Item "$sdk\src", "$sdk\onednn-3.1.1" -Recurse -Force
}

Step "live-captions"
& "$PSScriptRoot\package.ps1" -NoZip
Write-Host "`nDone: $root\dist\live-captions\start.cmd" -ForegroundColor Green
