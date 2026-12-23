# Starts live captions. Extra arguments are passed through, e.g.:
#   .\start.ps1 --engine m2m100
#   .\start.ps1 --list-devices
# The desktop shortcut runs this with powershell -NoExit, so the window stays open to read errors.
#
# If live-captions stops on an error or crashes, it is restarted after 3 s (the overlay page in OBS
# reconnects by itself). Ctrl+C stops it for good. Each restart is noted in logs\restarts.log.

$Host.UI.RawUI.WindowTitle = "Live captions - minimize, do not close"
$scriptArgs = $args

function Test-Ollama($url) {
    try { Invoke-RestMethod -Uri "$url/api/version" -TimeoutSec 1 | Out-Null; return $true }
    catch { return $false }
}

# The default translator is Ollama: make sure it is running (it does not start with Windows here)
# and its model is loaded with the same options live-captions uses (different options would reload
# it), so the first lines do not time out while it loads. The server is started hidden. If it is
# still not up, live-captions uses M2M100 and keeps retrying Ollama every 15 s.
# Runs before every (re)start: live-captions unloads the model when it exits.
function Start-Translator {
    foreach ($flag in @("--list-devices", "--help", "-h")) {
        if ($scriptArgs -contains $flag) { return }
    }
    $cfgPath = "$PSScriptRoot\config.json"
    $ci = [array]::IndexOf($scriptArgs, "--config")
    if ($ci -ge 0 -and $ci + 1 -lt $scriptArgs.Count) { $cfgPath = $scriptArgs[$ci + 1] }
    if (-not (Test-Path $cfgPath)) { return }
    $cfg = Get-Content $cfgPath -Raw -Encoding utf8 | ConvertFrom-Json
    $engine = $cfg.translation.engine
    $i = [array]::IndexOf($scriptArgs, "--engine")
    if ($i -ge 0 -and $i + 1 -lt $scriptArgs.Count) { $engine = $scriptArgs[$i + 1] }
    if ($engine -ne "ollama") { return }
    $o = $cfg.translation.ollama
    $url = if ($o.url) { $o.url.TrimEnd('/') } else { "http://127.0.0.1:11434" }
    if (-not (Test-Ollama $url)) {
        $exe = Join-Path $env:LOCALAPPDATA "Programs\Ollama\ollama.exe"
        if (Test-Path $exe) {
            Write-Host "Starting Ollama..."
            Start-Process $exe -ArgumentList "serve" -WindowStyle Hidden
            for ($i = 0; $i -lt 30 -and -not (Test-Ollama $url); $i++) { Start-Sleep -Milliseconds 500 }
        }
    }
    if (-not (Test-Ollama $url)) {
        Write-Host "Ollama is not available: using the backup translator, which is less accurate. In the packaged version, install-ollama.cmd sets it up." -ForegroundColor Yellow
    }
    elseif ($o.model) {
        Write-Host "Loading $($o.model)..."
        $body = @{ model = $o.model; keep_alive = -1; options = $o.options } | ConvertTo-Json -Depth 5
        try { Invoke-RestMethod -Uri "$url/api/generate" -Method Post -Body $body -ContentType "application/json" -TimeoutSec 60 | Out-Null }
        catch { Write-Host "Ollama could not load the model (is it downloaded?); captions start with the backup translator, which is less accurate." -ForegroundColor Yellow }
    }
}

# The GitHub release leaves out the Whisper model (GitHub's limit is 2 GB per file): fetch it on the
# first start. curl resumes a partial download; the hash decides whether the file is good.
function Get-WhisperModel {
    foreach ($flag in @("--list-devices", "--help", "-h", "--bench-mt")) {
        if ($scriptArgs -contains $flag) { return $true }
    }
    $cfgPath = "$PSScriptRoot\config.json"
    $ci = [array]::IndexOf($scriptArgs, "--config")
    if ($ci -ge 0 -and $ci + 1 -lt $scriptArgs.Count) { $cfgPath = $scriptArgs[$ci + 1] }
    if (-not (Test-Path -LiteralPath $cfgPath)) { return $true }
    $cfgPath = (Resolve-Path -LiteralPath $cfgPath).ProviderPath
    $model = (Get-Content -LiteralPath $cfgPath -Raw -Encoding utf8 | ConvertFrom-Json).asr.model
    if (-not [IO.Path]::IsPathRooted($model)) { $model = Join-Path (Split-Path $cfgPath) $model }
    if ((Test-Path -LiteralPath $model) -or (Split-Path $model -Leaf) -ne "ggml-large-v3-turbo.bin") { return $true }

    Write-Host "First start: downloading the speech model (1.6 GB). If it stops, start again to resume."
    New-Item -ItemType Directory -Force (Split-Path $model) | Out-Null
    & "$env:SystemRoot\System32\curl.exe" -L --fail --retry 5 -C - -o "$model.part" "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-large-v3-turbo.bin" | Out-Host
    if ($LASTEXITCODE -ne 0) {
        Write-Host "The download failed. Check the connection and the free disk space, then start again." -ForegroundColor Red
        return $false
    }
    if ((Get-FileHash -LiteralPath "$model.part").Hash -ne "1fc70f774d38eb169993ac391eea357ef47c88757ef72ee5943879b7e8e2bc69") {
        Remove-Item -LiteralPath "$model.part"
        Write-Host "The downloaded file was damaged and has been deleted. Start again to download it." -ForegroundColor Red
        return $false
    }
    Move-Item -LiteralPath "$model.part" $model
    return $true
}

if (-not (Get-WhisperModel)) { exit 1 }

$logDir = Join-Path $PSScriptRoot "logs"
$quickFails = 0
while ($true) {
    Start-Translator
    $started = Get-Date
    & "$PSScriptRoot\bin\live-captions.exe" @args
    $code = $LASTEXITCODE
    # 0: stopped with Ctrl+C (or a one-shot option like --list-devices). 2: bad command line.
    if ($code -eq 0 -or $code -eq 2) { break }

    # Failing again within a minute of starting, five times in a row, is a setup problem
    # (missing model, wrong mic name, ...), not a hiccup: stop and leave the error on screen.
    $quickFails = if (((Get-Date) - $started).TotalSeconds -lt 60) { $quickFails + 1 } else { 0 }
    $why = "live-captions exited with code 0x{0:X8} after {1:N0} s" -f $code, ((Get-Date) - $started).TotalSeconds
    New-Item -ItemType Directory -Force $logDir | Out-Null
    if ($quickFails -ge 5) {
        Add-Content -Encoding utf8 (Join-Path $logDir "restarts.log") "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') $why; giving up after 5 quick failures"
        Write-Host "`n$why. It failed 5 times in a row right after starting, so it is not restarted. See the error above and logs\." -ForegroundColor Red
        break
    }
    Add-Content -Encoding utf8 (Join-Path $logDir "restarts.log") "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') $why; restarting"
    Write-Host "`n$why. Restarting in 3 s (Ctrl+C to cancel)..." -ForegroundColor Yellow
    Start-Sleep -Seconds 3
}
